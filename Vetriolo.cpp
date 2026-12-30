#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

struct K { const char* id; const char* name; float def; const char* opts; };
static const K P[] = {
 {"wave","Onda",0,"Saw,Quadra,Morph,Fold,Formant,Wavetable"},{"pos","Position",.4f,0},{"motion","Motion",0,0},{"cutoff","Cutoff",.3f,0},{"reso","Risonanza",.7f,0},{"envmod","Env Mod",.55f,0},
 {"attack","Attack",0,0},{"decay","Decay",.3f,0},{"glide","Glide",.3f,0},{"accent","Accent",.6f,0},{"drvtype","Tipo drive",1,"Tape,Tube,Diode,Clip"},{"drive","Drive",.2f,0},
 {"buzztype","Tipo buzz",0,"Sine,Noise,Wide"},{"buzz","Buzz",0,0},{"buzzfreq","Buzz freq",.5f,0},{"notch","Notch",0,0},{"notchfreq","Notch freq",.5f,0},{"notchrate","Notch rate",.3f,0},
 {"char","Carattere",1,"Clean,Classic,Dirty,Acid,Wide,Digital"},{"drift","Drift",.15f,0},{"bass","Bass",.5f,0},{"bright","Bright",.5f,0},{"comp","Comp",.3f,0},{"chorus","Chorus",0,0},
 {"dmix","Delay",.15f,0},{"dfb","Feedback",.35f,0},{"rsize","Rev size",.4f,0},{"rmix","Riverbero",0,0},{"seq","Sequencer",0,"Off,On"},{"volume","Volume",.7f,0} };
constexpr int NP = 30, STEPS = 16;
static juce::String sid (const char* p, int i) { return p + juce::String (i); }

class Vetriolo : public juce::AudioProcessor
{
public:
    juce::AudioProcessorValueTreeState state;

    Vetriolo() : AudioProcessor (BusesProperties().withOutput ("Out", juce::AudioChannelSet::stereo(), true)),
                 state (*this, nullptr, "P", layout()) { held.ensureStorageAllocated (128); }

    static juce::AudioProcessorValueTreeState::ParameterLayout layout()
    {
        juce::AudioProcessorValueTreeState::ParameterLayout l;
        for (auto& k : P)
            if (k.opts) l.add (std::make_unique<juce::AudioParameterChoice> (juce::ParameterID { k.id, 1 }, k.name, juce::StringArray::fromTokens (k.opts, ",", ""), (int) k.def));
            else        l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { k.id, 1 }, k.name, 0.f, 1.f, k.def));
        juce::StringArray notes { "-" };
        for (int n = 0; n <= 24; ++n) notes.add (juce::MidiMessage::getMidiNoteName (36 + n, true, true, 3));
        for (int i = 0; i < STEPS; ++i)
        {
            l.add (std::make_unique<juce::AudioParameterChoice> (juce::ParameterID { sid ("note", i), 1 }, sid ("Nota ", i + 1), notes, i % 4 == 2 ? 0 : 1 + (i % 3 == 0 ? 12 : 0)));
            l.add (std::make_unique<juce::AudioParameterBool> (juce::ParameterID { sid ("acc", i), 1 }, sid ("Accent ", i + 1), i % 4 == 0));
            l.add (std::make_unique<juce::AudioParameterBool> (juce::ParameterID { sid ("sli", i), 1 }, sid ("Slide ", i + 1), i % 8 == 7));
        }
        return l;
    }

    float raw (const juce::String& id) const { return state.getRawParameterValue (id)->load(); }
    std::atomic<float> scope[256] {};

    void prepareToPlay (double rate, int) override
    {
        sr = rate;
        delay.assign ((size_t) (sr * 4.0), 0.f);
        write = 0; phase = 0; env = amp = 0; held.clearQuick();
        for (auto& v : s) v = 0;
        juce::dsp::ProcessSpec spec { sr, 8192, 2 };
        chorus.prepare (spec); comp.prepare (spec); reverb.prepare (spec);
        notchF.prepare ({ sr, 8192, 1 }); notchF.setType (juce::dsp::StateVariableTPTFilterType::bandpass); notchF.setResonance (2.0f);
        lastStep = -1; lfo = low = high = 0;
    }
    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        juce::ScopedNoDenormals noDenormals;
        float v[NP];
        for (int i = 0; i < NP; ++i) v[i] = raw (P[i].id);
        auto V = [&v] (const char* id) { for (int i = 0; i < NP; ++i) if (std::strcmp (P[i].id, id) == 0) return v[i]; return 0.f; };
        const int wave = (int) V("wave"), drv = (int) V("drvtype"), bt = (int) V("buzztype"), ch = (int) V("char");
        const double pos = V("pos"), motion = V("motion"), cut = V("cutoff"), envmod = V("envmod"), acct = V("accent"),
                     drive = V("drive"), buzz = V("buzz"), notch = V("notch"), drift = V("drift"), bass = V("bass"), bright = V("bright");
        const double attack = 0.003 + V("attack") * 0.3, decayK = 0.1 + V("decay") * 2.0, glideTime = 0.005 + V("glide") * 0.2;
        const double buzzHz = 60.0 * std::pow (80.0, (double) V("buzzfreq")), rate = 0.05 + V("notchrate") * 4.0;
        const double reso = juce::jmin (1.0, V("reso") * (ch == 3 ? 1.1 : ch == 0 ? 0.9 : 1.0));
        const float dmix = V("dmix"), dfb = V("dfb") * 0.85f, vol = V("volume");

        double bpm = 130.0, ppq = 0; bool playing = false;
        if (auto* head = getPlayHead())
            if (auto ph = head->getPosition())
            {
                if (auto t = ph->getBpm()) bpm = *t;
                if (auto q = ph->getPpqPosition()) ppq = *q;
                playing = ph->getIsPlaying();
            }
        const auto dlen = (size_t) juce::jlimit (1.0, (double) delay.size() - 1, sr * 45.0 / bpm);
        const bool seq = V("seq") > 0.5f && playing;
        if (! seq && lastStep >= 0) { held.clearQuick(); lastStep = -1; }

        auto it = midi.begin();
        for (int n = 0; n < buffer.getNumSamples(); ++n)
        {
            while (it != midi.end() && (*it).samplePosition <= n) { handle ((*it).getMessage()); ++it; }

            if (seq)
            {
                const double sp = juce::jmax (0.0, (ppq + n * bpm / (60.0 * sr)) * 4.0);
                const int step = (int) sp % STEPS;
                const int note = (int) raw (sid ("note", step));
                const bool slide = raw (sid ("sli", step)) > 0.5f;
                if (step != lastStep)
                {
                    lastStep = step;
                    const bool tie = slide && ! held.isEmpty();
                    held.clearQuick();
                    if (note > 0) { held.add (35 + note); start (35 + note, raw (sid ("acc", step)) > 0.5f, tie); }
                }
                else if (sp - std::floor (sp) > 0.6 && raw (sid ("sli", (step + 1) % STEPS)) < 0.5f) held.clearQuick();
            }

            freq += (target - freq) * (1.0 - std::exp (-1.0 / (glideTime * sr)));
            lfo += rate / sr; if (lfo >= 1.0) lfo -= 1.0;
            const double wob = std::sin (juce::MathConstants<double>::twoPi * lfo);
            const double dt = freq / sr * (1.0 + drift * 0.01 * wob);
            phase += dt; if (phase >= 1.0) phase -= 1.0;
            const double m = juce::jlimit (0.0, 1.0, pos + motion * 0.5 * wob);
            const double tau = juce::MathConstants<double>::twoPi;

            const double saw = 2.0 * phase - 1.0 - blep (phase, dt);
            const double width = 0.5 - (wave == 1 ? m * 0.4 : 0.0);
            const double sq = (phase < width ? 1.0 : -1.0) + blep (phase, dt) - blep (std::fmod (phase + 1.0 - width, 1.0), dt);
            double osc = saw;
            if (wave == 1) osc = sq;
            if (wave == 2) osc = saw + (sq - saw) * m;
            if (wave == 3) osc = std::sin (std::sin (tau * phase) * (1.5 + m * 6.0));
            if (wave == 4) osc = std::sin (tau * phase * (2.0 + m * 8.0)) * (1.0 - phase) * 1.6;
            if (wave == 5)
            {
                const double x = m * 3.0; const int f = juce::jmin (2, (int) x);
                auto table = [&] (int t) { double o = 0; for (int h = 1; h <= 8 && h * freq < sr * 0.45; ++h) o += std::sin (tau * h * phase) * (t == 0 ? (h == 1) : t == 1 ? 1.0 / h : t == 2 ? (h % 2) * 1.0 / h : (h == 1 || h > 4) * 0.4); return o; };
                osc = table (f) + (table (f + 1) - table (f)) * (x - f);
            }
            if (bt == 1) osc += buzz * (noise.nextDouble() - 0.5) * 0.8;
            else
            {
                buzzPh += buzzHz / sr; if (buzzPh >= 1.0) buzzPh -= 1.0;
                osc += buzz * 0.4 * (std::sin (tau * buzzPh) + (bt == 2 ? std::sin (tau * buzzPh * 1.51) : 0.0));
            }

            const double acc = accented ? acct : 0.0;
            env *= std::exp (-3.0 / ((accented ? 0.2 : decayK) * sr));
            const double fc = juce::jlimit (20.0, sr * 0.45, 60.0 * std::pow (50.0, cut) * std::pow (2.0, env * (envmod * 4.0 + acc * 2.0)));
            const double g = std::tan (juce::MathConstants<double>::pi * fc / sr);
            const double G = g / (1.0 + g), k = reso * 3.9;
            const double S = (G*G*G*s[0] + G*G*s[1] + G*s[2] + s[3]) / (1.0 + g);
            double y = std::tanh ((osc * 0.6 * (1.0 + 0.4 * k) - k * S) / (1.0 + k * G*G*G*G));
            for (auto& z : s) { const double d = (y - z) * G; y = d + z; z = y + d; }

            const double gate = held.isEmpty() ? 0.0 : 1.0;
            amp += (gate - amp) * (1.0 - std::exp (-1.0 / ((gate > amp ? attack : 0.008) * sr)));
            const double gain = 1.0 + drive * 15.0 + (ch == 2 ? 4.0 : 0.0);
            double x = y * gain;
            if (drv == 0) x = x / (1.0 + std::abs (x));
            else if (drv == 1) x = std::tanh (x + 0.3) - std::tanh (0.3);
            else if (drv == 2) x = x > 0 ? 1.0 - std::exp (-x) : -0.5 * (1.0 - std::exp (x * 2.0));
            else x = juce::jlimit (-0.8, 0.8, x);
            if (ch == 5) x = std::round (x * 24.0) / 24.0;

            low  += (x - low)  * (1.0 - std::exp (-tau * 150.0 / sr));
            high += (x - high) * (1.0 - std::exp (-tau * 3000.0 / sr));
            x += low * (bass - 0.5) * 2.0 + (x - high) * (bright - 0.5) * 2.0;

            notchF.setCutoffFrequency ((float) juce::jlimit (40.0, sr * 0.4, 100.0 * std::pow (60.0, (double) V("notchfreq")) * std::pow (2.0, wob)));
            x -= notch * notchF.processSample (0, (float) x) * 0.5;

            const float dry = (float) (x * 0.45 * amp * (1.0 + acc * 0.6));
            const float echo = delay[(write + delay.size() - dlen) % delay.size()];
            delay[write] = dry + echo * dfb;
            write = (write + 1) % delay.size();
            for (int c = 0; c < buffer.getNumChannels(); ++c) buffer.setSample (c, n, dry + echo * dmix);
        }

        juce::dsp::AudioBlock<float> block (buffer);
        juce::dsp::ProcessContextReplacing<float> ctx (block);
        comp.setThreshold (-30.0f * V("comp")); comp.setRatio (4.0f); comp.process (ctx);
        chorus.setMix (ch == 4 ? juce::jmax (0.3f, V("chorus") * 0.5f) : V("chorus") * 0.5f); chorus.setDepth (0.3f); chorus.setRate (0.8f); chorus.setCentreDelay (8.0f); chorus.process (ctx);
        juce::Reverb::Parameters r; r.roomSize = V("rsize"); r.wetLevel = V("rmix") * 0.5f; r.dryLevel = 1.0f - V("rmix") * 0.4f; r.width = 1.0f;
        reverb.setParameters (r); reverb.process (ctx);
        for (int c = 0; c < buffer.getNumChannels(); ++c)
            for (int n = 0; n < buffer.getNumSamples(); ++n)
                buffer.setSample (c, n, std::tanh (buffer.getSample (c, n) * vol * 1.4f));
        for (int i = 0; i < 256 && i * 4 < buffer.getNumSamples(); ++i) scope[i] = buffer.getSample (0, i * 4);
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Vetriolo"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 4.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock& d) override
    {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary (*xml, d);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size)) state.replaceState (juce::ValueTree::fromXml (*xml));
    }

private:
    static double blep (double t, double dt)
    {
        if (t < dt)       { t /= dt;             return t + t - t * t - 1.0; }
        if (t > 1.0 - dt) { t = (t - 1.0) / dt;  return t * t + t + t + 1.0; }
        return 0.0;
    }

    void start (int note, bool accent, bool slide)
    {
        target = juce::MidiMessage::getMidiNoteInHertz (note);
        if (! slide) { freq = target; env = 1.0; accented = accent; }
    }

    void handle (const juce::MidiMessage& m)
    {
        if (m.isNoteOn())
        {
            const bool slide = ! held.isEmpty();
            held.removeFirstMatchingValue (m.getNoteNumber());
            held.add (m.getNoteNumber());
            start (m.getNoteNumber(), m.getVelocity() > 100, slide);
        }
        else if (m.isNoteOff())
        {
            held.removeFirstMatchingValue (m.getNoteNumber());
            if (! held.isEmpty()) target = juce::MidiMessage::getMidiNoteInHertz (held.getLast());
        }
        else if (m.isAllNotesOff() || m.isAllSoundOff()) held.clearQuick();
    }

    juce::Array<int> held;
    std::vector<float> delay;
    size_t write = 0;
    double sr = 44100, phase = 0, freq = 110, target = 110, env = 0, amp = 0, s[4] {};
    bool accented = false;
    double lfo = 0, buzzPh = 0, low = 0, high = 0;
    int lastStep = -1;
    juce::Random noise;
    juce::dsp::Chorus<float> chorus;
    juce::dsp::Compressor<float> comp;
    juce::dsp::Reverb reverb;
    juce::dsp::StateVariableTPTFilter<float> notchF;
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
    using A = juce::AudioProcessorValueTreeState;
public:
    explicit Editor (Vetriolo& v) : AudioProcessorEditor (v), proc (v)
    {
        for (int i = 0; i < NP; ++i)
        {
            if (P[i].opts) addBox (P[i].id);
            else
            {
                auto* k = knobs.add (new juce::Slider (juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::NoTextBox));
                k->setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xffb6ff3b));
                k->setPopupDisplayEnabled (true, false, this);
                addAndMakeVisible (k);
                sa.add (new A::SliderAttachment (v.state, P[i].id, *k));
                order.add (k);
            }
        }
        for (int i = 0; i < STEPS; ++i)
        {
            addBox (sid ("note", i));
            addToggle (sid ("acc", i), "Acc");
            addToggle (sid ("sli", i), "Sli");
        }
        random.onClick = [this] { randomise(); };
        addAndMakeVisible (random);
        setSize (960, 620);
        startTimerHz (25);
    }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff14201a));
        g.setColour (juce::Colour (0xffb6ff3b));
        g.setFont (28.0f);
        g.drawText ("VETRIOLO", 20, 8, 250, 36, juce::Justification::centredLeft);
        juce::Path w;
        for (int i = 0; i < 256; ++i)
        {
            const float x = 300.0f + i * 2.4f, y = 30.0f - proc.scope[i].load() * 24.0f;
            if (i == 0) w.startNewSubPath (x, y); else w.lineTo (x, y);
        }
        g.strokePath (w, juce::PathStrokeType (1.5f));
        g.setColour (juce::Colours::white);
        g.setFont (13.0f);
        for (int i = 0; i < NP; ++i) g.drawText (P[i].name, 96 * (i % 10), 62 + 100 * (i / 10), 96, 16, juce::Justification::centred);
    }
    void resized() override
    {
        for (int i = 0; i < NP; ++i)
        {
            const int x = 96 * (i % 10), y = 80 + 100 * (i / 10);
            if (P[i].opts) order[i]->setBounds (x + 4, y + 20, 88, 26);
            else           order[i]->setBounds (x + 12, y, 72, 72);
        }
        for (int i = 0; i < STEPS; ++i)
        {
            const int x = 8 + 59 * i;
            order[NP + i * 3]->setBounds (x, 420, 56, 28);
            order[NP + i * 3 + 1]->setBounds (x, 456, 56, 24);
            order[NP + i * 3 + 2]->setBounds (x, 484, 56, 24);
        }
        random.setBounds (380, 550, 200, 36);
    }
private:
    void addBox (const juce::String& id)
    {
        auto* c = boxes.add (new juce::ComboBox());
        if (auto* p = dynamic_cast<juce::AudioParameterChoice*> (proc.state.getParameter (id))) c->addItemList (p->choices, 1);
        addAndMakeVisible (c);
        ca.add (new A::ComboBoxAttachment (proc.state, id, *c));
        order.add (c);
    }
    void addToggle (const juce::String& id, const char* text)
    {
        auto* t = toggles.add (new juce::ToggleButton (text));
        addAndMakeVisible (t);
        ba.add (new A::ButtonAttachment (proc.state, id, *t));
        order.add (t);
    }
    void randomise()
    {
        auto& r = juce::Random::getSystemRandom();
        auto set = [this] (const juce::String& id, float x) { proc.state.getParameter (id)->setValueNotifyingHost (x); };
        for (auto* id : { "wave","pos","motion","cutoff","reso","envmod","decay","drive","drvtype","char" }) set (id, r.nextFloat());
        const int scale[] = { 0, 3, 5, 7, 10, 12, 15 };
        for (int i = 0; i < STEPS; ++i)
        {
            set (sid ("note", i), r.nextFloat() < 0.2f ? 0.0f : (1 + scale[r.nextInt (7)]) / 25.0f);
            set (sid ("acc", i), r.nextFloat() < 0.3f);
            set (sid ("sli", i), r.nextFloat() < 0.2f);
        }
    }
    void timerCallback() override { repaint (0, 0, 960, 56); }

    Vetriolo& proc;
    juce::OwnedArray<juce::Slider> knobs;
    juce::OwnedArray<juce::ComboBox> boxes;
    juce::OwnedArray<juce::ToggleButton> toggles;
    juce::OwnedArray<A::SliderAttachment> sa;
    juce::OwnedArray<A::ComboBoxAttachment> ca;
    juce::OwnedArray<A::ButtonAttachment> ba;
    juce::Array<juce::Component*> order;
    juce::TextButton random { "RANDOMIZE" };
};

juce::AudioProcessorEditor* Vetriolo::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Vetriolo(); }

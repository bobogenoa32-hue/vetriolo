#include <juce_audio_utils/juce_audio_utils.h>

static const char* ids[]   = { "shape","cutoff","reso","envmod","decay","accent","glide","drive","dmix","volume" };
static const char* names[] = { "Saw / Quadra","Cutoff","Risonanza","Env Mod","Decay","Accent","Glide","Drive","Delay","Volume" };
static const float defs[]  = { 0.f,.3f,.7f,.6f,.3f,.6f,.3f,.25f,.15f,.7f };

class Vetriolo : public juce::AudioProcessor
{
public:
    juce::AudioProcessorValueTreeState state;

    Vetriolo() : AudioProcessor (BusesProperties().withOutput ("Out", juce::AudioChannelSet::stereo(), true)),
                 state (*this, nullptr, "P", layout()) { held.ensureStorageAllocated (128); }

    static juce::AudioProcessorValueTreeState::ParameterLayout layout()
    {
        juce::AudioProcessorValueTreeState::ParameterLayout l;
        for (int i = 0; i < 10; ++i)
            l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { ids[i], 1 }, names[i], 0.f, 1.f, defs[i]));
        return l;
    }

    void prepareToPlay (double rate, int) override
    {
        sr = rate;
        delay.assign ((size_t) (sr * 4.0), 0.f);
        write = 0; phase = 0; env = amp = 0; held.clearQuick();
        for (auto& v : s) v = 0;
    }
    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        juce::ScopedNoDenormals noDenormals;
        float p[10];
        for (int i = 0; i < 10; ++i) p[i] = state.getRawParameterValue (ids[i])->load();

        double bpm = 130.0;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
                if (auto b = pos->getBpm()) bpm = *b;
        const auto dlen = (size_t) juce::jlimit (1.0, (double) delay.size() - 1, sr * 45.0 / bpm); // 3/16

        auto it = midi.begin();
        for (int n = 0; n < buffer.getNumSamples(); ++n)
        {
            while (it != midi.end() && (*it).samplePosition <= n) { handle ((*it).getMessage()); ++it; }

            const double glideTime = 0.005 + p[6] * 0.2;
            freq += (target - freq) * (1.0 - std::exp (-1.0 / (glideTime * sr)));
            const double dt = freq / sr;
            phase += dt; if (phase >= 1.0) phase -= 1.0;

            const double saw = 2.0 * phase - 1.0 - blep (phase, dt);
            double sq = (phase < 0.5 ? 1.0 : -1.0) + blep (phase, dt) - blep (std::fmod (phase + 0.5, 1.0), dt);
            const double osc = saw + (sq - saw) * p[0];

            const double acc = accented ? p[5] : 0.0;
            const double decay = accented ? 0.2 : 0.1 + p[4] * 2.0;
            env *= std::exp (-1.0 / (decay * sr / 3.0));
            const double fc = juce::jlimit (20.0, sr * 0.45,
                60.0 * std::pow (50.0, (double) p[1]) * std::pow (2.0, env * (p[3] * 4.0 + acc * 2.0)));

            // filtro ladder a 4 poli con risonanza
            const double g = std::tan (juce::MathConstants<double>::pi * fc / sr);
            const double G = g / (1.0 + g), k = p[2] * 3.9;
            const double S = (G*G*G*s[0] + G*G*s[1] + G*s[2] + s[3]) / (1.0 + g);
            double y = std::tanh ((osc * 0.6 * (1.0 + 0.4 * k) - k * S) / (1.0 + k * G*G*G*G));
            for (auto& z : s) { const double v = (y - z) * G; y = v + z; z = y + v; }

            amp += ((held.isEmpty() ? 0.0 : 1.0) - amp) * (1.0 - std::exp (-1.0 / (0.004 * sr)));
            const double gain = 1.0 + p[7] * 15.0;
            const float dry = (float) (std::tanh (y * gain) / std::tanh (gain * 0.5) * 0.5 * amp * (1.0 + acc * 0.6));

            const float echo = delay[(write + delay.size() - dlen) % delay.size()];
            delay[write] = dry + echo * 0.4f;
            write = (write + 1) % delay.size();

            const float out = (float) std::tanh ((dry + echo * p[8]) * p[9]);
            for (int c = 0; c < buffer.getNumChannels(); ++c) buffer.setSample (c, n, out);
        }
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

    void handle (const juce::MidiMessage& m)
    {
        if (m.isNoteOn())
        {
            const bool slide = ! held.isEmpty();
            held.removeFirstMatchingValue (m.getNoteNumber());
            held.add (m.getNoteNumber());
            target = juce::MidiMessage::getMidiNoteInHertz (m.getNoteNumber());
            if (! slide) { freq = target; env = 1.0; accented = m.getVelocity() > 100; }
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
};

class Editor : public juce::AudioProcessorEditor
{
public:
    explicit Editor (Vetriolo& v) : AudioProcessorEditor (v)
    {
        for (int i = 0; i < 10; ++i)
        {
            auto& k = knobs[i];
            k.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            k.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 70, 18);
            k.setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xffb6ff3b));
            k.setColour (juce::Slider::thumbColourId, juce::Colours::white);
            addAndMakeVisible (k);
            attach[i] = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (v.state, ids[i], k);
            k.setNumDecimalPlacesToDisplay (2);
        }
        setSize (600, 320);
    }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff14201a));
        g.setColour (juce::Colour (0xffb6ff3b));
        g.setFont (30.0f);
        g.drawText ("VETRIOLO", 20, 10, 300, 40, juce::Justification::centredLeft);
        g.setColour (juce::Colours::white);
        g.setFont (14.0f);
        for (int i = 0; i < 10; ++i)
            g.drawText (names[i], 120 * (i % 5), 62 + 125 * (i / 5), 120, 20, juce::Justification::centred);
    }
    void resized() override
    {
        for (int i = 0; i < 10; ++i) knobs[i].setBounds (120 * (i % 5) + 10, 82 + 125 * (i / 5), 100, 100);
    }
private:
    juce::Slider knobs[10];
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attach[10];
};

juce::AudioProcessorEditor* Vetriolo::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Vetriolo(); }

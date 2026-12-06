// jstrtune - fast, clean-ish underground rap autotune with a jester face (JUCE, VST3)
// Detection: YIN on a half-rate copy of the signal (cheap + accurate).
// Correction: snap to the notes you switch on, with a note stabilizer (hysteresis) like MetaTune.
// Shifting: two-head crossfaded delay line, then optional gloss (air) and grit.

#include <juce_audio_utils/juce_audio_utils.h>
#include <atomic>
#include <cmath>
#include <vector>
#include <algorithm>

namespace
{
    const juce::StringArray keyNames { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };
    const juce::StringArray stabNames { "None","Short","Mid","Long" };
    constexpr int kNoNote = -1000;

    struct Shifter
    {
        std::vector<float> buf;
        int len = 0, w = 0, win = 1;
        float phase = 0.0f;

        void prepare (int windowSamples)
        {
            win = windowSamples;
            len = windowSamples * 2 + 8;
            buf.assign ((size_t) len, 0.0f);
            w = 0; phase = 0.0f;
        }

        float read (float delay) const
        {
            float rp = (float) w - delay;
            while (rp < 0.0f) rp += (float) len;
            int i0 = (int) rp; float fr = rp - (float) i0;
            int i1 = (i0 + 1) % len;
            return buf[(size_t) i0] * (1.0f - fr) + buf[(size_t) i1] * fr;
        }

        float process (float x, float ratio)
        {
            buf[(size_t) w] = x;
            float out = 0.0f;
            for (int h = 0; h < 2; ++h)
            {
                float p = phase + 0.5f * (float) h;
                p -= std::floor (p);
                float g = std::sin (juce::MathConstants<float>::pi * p);
                out += read (p * (float) win + 1.0f) * g * g;
            }
            phase += (1.0f - ratio) / (float) win;
            phase -= std::floor (phase);
            w = (w + 1) % len;
            return out;
        }
    };
}

//==============================================================================
class JstrTune : public juce::AudioProcessor
{
public:
    JstrTune()
        : AudioProcessor (BusesProperties()
              .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
              .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
          apvts (*this, nullptr, "STATE", createLayout())
    {
        for (int k = 0; k < 12; ++k)
            noteP[k] = apvts.getRawParameterValue ("n" + juce::String (k));
        pSpeed  = apvts.getRawParameterValue ("speed");
        pAmount = apvts.getRawParameterValue ("amount");
        pStab   = apvts.getRawParameterValue ("stab");
        pGloss  = apvts.getRawParameterValue ("gloss");
        pGrit   = apvts.getRawParameterValue ("grit");
        pMix    = apvts.getRawParameterValue ("mix");
        pOut    = apvts.getRawParameterValue ("out");
    }

    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout()
    {
        using namespace juce;
        std::vector<std::unique_ptr<RangedAudioParameter>> p;
        for (int k = 0; k < 12; ++k)
            p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "n" + String (k), 1 }, keyNames[k], true));
        p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "speed", 1 }, "Speed (ms)",
                     NormalisableRange<float> (0.0f, 200.0f, 0.1f, 0.4f), 8.0f));
        p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "amount", 1 }, "Amount",
                     NormalisableRange<float> (0.0f, 1.0f, 0.001f), 1.0f));
        p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { "stab", 1 }, "Stabilizer", stabNames, 1));
        p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "gloss", 1 }, "Gloss",
                     NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.3f));
        p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "grit", 1 }, "Grit",
                     NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.15f));
        p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "mix", 1 }, "Mix",
                     NormalisableRange<float> (0.0f, 1.0f, 0.001f), 1.0f));
        p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "out", 1 }, "Output (dB)",
                     NormalisableRange<float> (-12.0f, 12.0f, 0.1f), 0.0f));
        return { p.begin(), p.end() };
    }

    const juce::String getName() const override { return "jstrtune"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        return l.getMainInputChannelSet() == l.getMainOutputChannelSet()
            && (l.getMainOutputChannelSet() == juce::AudioChannelSet::mono()
             || l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo());
    }

    void prepareToPlay (double sr, int) override
    {
        sampleRate = sr;
        for (auto& s : shifter) s.prepare ((int) (0.025 * sr));
        ring.assign ((size_t) N, 0.0f);
        frame.assign ((size_t) N, 0.0f);
        cmnd.assign ((size_t) N / 2, 0.0f);
        wp = 0; decPhase = 0; decAcc = 0.0f; hopCount = 0;
        offset = 0.0f; target = 0.0f; unvoicedCount = 0;
        curNote = kNoNote; candNote = kNoNote; candCount = 0;
        lp[0] = lp[1] = 0.0f;
    }
    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int nCh = juce::jmin (buffer.getNumChannels(), 2);
        const int n = buffer.getNumSamples();

        int mask = 0;
        for (int k = 0; k < 12; ++k)
            if (noteP[k]->load() > 0.5f) mask |= (1 << k);

        const float speed = pSpeed->load();
        const float amount = pAmount->load();
        const int stabIdx = juce::jlimit (0, 3, (int) pStab->load());
        const float gloss = pGloss->load();
        const float grit = pGrit->load();
        const float mix = pMix->load();
        const float outGain = juce::Decibels::decibelsToGain (pOut->load());

        static const float stabMs[4] = { 0.0f, 40.0f, 90.0f, 160.0f };
        const float hopMs = 1000.0f * (float) hopIn / (float) sampleRate;
        const int stabFrames = stabMs[stabIdx] <= 0.0f ? 0 : juce::jmax (1, (int) std::ceil (stabMs[stabIdx] / hopMs));

        const float coeff = speed < 0.05f ? 1.0f
                          : 1.0f - std::exp (-1.0f / (speed * 0.001f * (float) sampleRate));
        const float drive = 1.0f + grit * 5.0f;
        const float driveNorm = 1.0f / std::tanh (drive);
        const float lpA = 1.0f - std::exp (-juce::MathConstants<float>::twoPi * 4000.0f / (float) sampleRate);

        float sumSq = 0.0f;

        for (int i = 0; i < n; ++i)
        {
            float mono = 0.0f;
            for (int c = 0; c < nCh; ++c) mono += buffer.getReadPointer (c)[i];
            mono /= (float) juce::jmax (1, nCh);
            sumSq += mono * mono;

            // half-rate copy for detection
            if (decPhase == 0) { decAcc = mono; decPhase = 1; }
            else
            {
                ring[(size_t) wp] = 0.5f * (decAcc + mono);
                wp = (wp + 1) % N;
                decPhase = 0;
            }

            if (++hopCount >= hopIn)
            {
                hopCount = 0;
                onPitch (detect(), mask, amount, stabFrames);
            }

            offset += coeff * (target - offset);
            const float ratio = std::exp2 (offset / 12.0f);

            for (int c = 0; c < nCh; ++c)
            {
                float* d = buffer.getWritePointer (c);
                float dry = d[i];
                float wet = shifter[c].process (dry, ratio);

                if (gloss > 0.0f)
                {
                    lp[c] += lpA * (wet - lp[c]);
                    wet += (wet - lp[c]) * gloss * 1.2f;
                }
                if (grit > 0.0f)
                    wet = std::tanh (wet * drive) * driveNorm;

                d[i] = (dry * (1.0f - mix) + wet * mix) * outGain;
            }
        }

        uiShift.store (offset);
        uiLevel.store (std::sqrt (sumSq / (float) juce::jmax (1, n)));
    }

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        if (auto xml = apvts.copyState().createXml()) copyXmlToBinary (*xml, dest);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
    }

    juce::AudioProcessorValueTreeState apvts;
    std::atomic<float> uiMidi { 0.0f }, uiShift { 0.0f }, uiLevel { 0.0f };

private:
    void onPitch (float f0, int mask, float amount, int stabFrames)
    {
        if (f0 > 0.0f)
        {
            unvoicedCount = 0;
            const float midi = 69.0f + 12.0f * std::log2 (f0 / 440.0f);
            uiMidi.store (midi);

            const int centre = (int) std::round (midi);
            float best = 1e9f; int bestNote = kNoNote;
            for (int k = -6; k <= 6; ++k)
            {
                const int note = centre + k;
                const int degree = ((note % 12) + 12) % 12;
                if (mask & (1 << degree))
                {
                    const float d = std::abs ((float) note - midi);
                    if (d < best) { best = d; bestNote = note; }
                }
            }
            if (bestNote == kNoNote) { target = 0.0f; curNote = kNoNote; return; }

            // note stabilizer: hold the current note unless the new one lasts long enough
            if (curNote == kNoNote || stabFrames == 0 || std::abs (midi - (float) curNote) > 0.9f)
            {
                curNote = bestNote; candNote = kNoNote; candCount = 0;
            }
            else if (bestNote != curNote)
            {
                if (bestNote == candNote) ++candCount; else { candNote = bestNote; candCount = 1; }
                if (candCount >= stabFrames) { curNote = bestNote; candNote = kNoNote; candCount = 0; }
            }
            else { candNote = kNoNote; candCount = 0; }

            target = ((float) curNote - midi) * amount;
        }
        else
        {
            ++unvoicedCount;
            if (unvoicedCount > 3) curNote = kNoNote;
            if (unvoicedCount > 8) { target = 0.0f; uiMidi.store (0.0f); }
        }
    }

    // YIN on the half-rate ring. Returns Hz (of the original signal) or 0 if unvoiced.
    float detect()
    {
        for (int j = 0; j < N; ++j) frame[(size_t) j] = ring[(size_t) ((wp + j) % N)];

        float energy = 0.0f;
        for (int j = 0; j < N; ++j) energy += frame[(size_t) j] * frame[(size_t) j];
        if (energy / (float) N < 2e-6f) return 0.0f;

        const double sr2 = sampleRate * 0.5;
        const int half = N / 2;
        const int tauMin = juce::jmax (2, (int) (sr2 / 800.0));
        const int tauMax = juce::jmin (half - 1, (int) (sr2 / 70.0));

        float running = 0.0f;
        cmnd[0] = 1.0f;
        for (int tau = 1; tau <= tauMax; ++tau)
        {
            float s = 0.0f;
            for (int j = 0; j < half; ++j)
            {
                const float dlt = frame[(size_t) j] - frame[(size_t) (j + tau)];
                s += dlt * dlt;
            }
            running += s;
            cmnd[(size_t) tau] = running > 0.0f ? s * (float) tau / running : 1.0f;
        }

        const float threshold = 0.15f;
        int found = -1;
        for (int tau = tauMin; tau <= tauMax; ++tau)
        {
            if (cmnd[(size_t) tau] < threshold)
            {
                while (tau + 1 <= tauMax && cmnd[(size_t) (tau + 1)] < cmnd[(size_t) tau]) ++tau;
                found = tau; break;
            }
        }
        if (found < 0) return 0.0f;

        float tauF = (float) found;
        if (found > 1 && found < tauMax)
        {
            const float a = cmnd[(size_t) (found - 1)], b = cmnd[(size_t) found], c = cmnd[(size_t) (found + 1)];
            const float den = a - 2.0f * b + c;
            if (std::abs (den) > 1e-9f) tauF += 0.5f * (a - c) / den;
        }
        return (float) sr2 / tauF;
    }

    static constexpr int N = 1024;     // half-rate analysis window
    static constexpr int hopIn = 256;  // detection every 256 input samples

    Shifter shifter[2];
    std::atomic<float>* noteP[12] {};
    std::atomic<float> *pSpeed = nullptr, *pAmount = nullptr, *pStab = nullptr, *pGloss = nullptr,
                       *pGrit = nullptr, *pMix = nullptr, *pOut = nullptr;
    std::vector<float> ring, frame, cmnd;
    double sampleRate = 44100.0;
    int wp = 0, decPhase = 0, hopCount = 0, unvoicedCount = 0;
    int curNote = kNoNote, candNote = kNoNote, candCount = 0;
    float decAcc = 0.0f, offset = 0.0f, target = 0.0f;
    float lp[2] { 0.0f, 0.0f };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (JstrTune)
};

//==============================================================================
// UI  (red + white + grey, jester face)
namespace
{
    const juce::Colour kRed   { 0xffd6232e };
    const juce::Colour kRedDk { 0xff8c0f18 };

    juce::Font F (float size, bool bold = false)
    {
        return juce::Font (juce::FontOptions (size, bold ? juce::Font::bold : juce::Font::plain));
    }

    class JstrLook : public juce::LookAndFeel_V4
    {
    public:
        void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                               float startA, float endA, juce::Slider&) override
        {
            auto b = juce::Rectangle<float> ((float) x, (float) y, (float) w, (float) h).reduced (6.0f);
            const float r = juce::jmin (b.getWidth(), b.getHeight()) * 0.5f;
            const auto c = b.getCentre();
            const float angle = startA + pos * (endA - startA);
            const float arcW = r * 0.10f;
            const float ar = r - arcW * 0.5f;

            juce::Path track;
            track.addCentredArc (c.x, c.y, ar, ar, 0.0f, startA, endA, true);
            g.setColour (juce::Colour (0xff3a3a40));
            g.strokePath (track, juce::PathStrokeType (arcW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

            juce::Path val;
            val.addCentredArc (c.x, c.y, ar, ar, 0.0f, startA, angle, true);
            g.setColour (kRed);
            g.strokePath (val, juce::PathStrokeType (arcW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

            const float br = r * 0.66f;
            g.setGradientFill (juce::ColourGradient (juce::Colour (0xff5b5b62), c.x - br * 0.4f, c.y - br * 0.5f,
                                                     juce::Colour (0xff1b1b1e), c.x + br, c.y + br, true));
            g.fillEllipse (c.x - br, c.y - br, br * 2.0f, br * 2.0f);
            g.setColour (juce::Colour (0xff6a6a72));
            g.drawEllipse (c.x - br, c.y - br, br * 2.0f, br * 2.0f, 1.0f);

            juce::Path ptr;
            ptr.addRoundedRectangle (-1.8f, -br + 4.0f, 3.6f, br * 0.38f, 1.5f);
            g.setColour (juce::Colours::white);
            g.fillPath (ptr, juce::AffineTransform::rotation (angle).translated (c.x, c.y));
        }
    };

    const int whitePc[7] = { 0, 2, 4, 5, 7, 9, 11 };
    const int blackPc[5] = { 1, 3, 6, 8, 10 };
    const int blackAfter[5] = { 0, 1, 3, 4, 5 };

    bool inScale (int scale, int degree)
    {
        static const int iv[5][12] = {
            { 1,1,1,1,1,1,1,1,1,1,1,1 },
            { 1,0,1,0,1,1,0,1,0,1,0,1 },
            { 1,0,1,1,0,1,0,1,1,0,1,0 },
            { 1,0,0,1,0,1,0,1,0,0,1,0 },
            { 1,0,1,1,0,1,0,1,1,0,0,1 } };
        return iv[scale][degree] != 0;
    }
}

class JstrPiano : public juce::Component
{
public:
    JstrPiano (JstrTune& p) : proc (p) {}
    int detected = -1;

    bool isOn (int pc) const { return proc.apvts.getRawParameterValue ("n" + juce::String (pc))->load() > 0.5f; }

    juce::Rectangle<float> whiteRect (int i) const
    {
        const float kw = (float) getWidth() / 7.0f;
        return { kw * (float) i, 0.0f, kw, (float) getHeight() };
    }
    juce::Rectangle<float> blackRect (int i) const
    {
        const float kw = (float) getWidth() / 7.0f, bw = kw * 0.6f;
        return { kw * (float) (blackAfter[i] + 1) - bw * 0.5f, 0.0f, bw, (float) getHeight() * 0.62f };
    }

    void paint (juce::Graphics& g) override
    {
        for (int i = 0; i < 7; ++i)
        {
            const int pc = whitePc[i];
            const bool on = isOn (pc);
            auto r = whiteRect (i).reduced (1.5f);
            g.setColour (on ? juce::Colour (0xfff4f4f6) : juce::Colour (0xff34343a));
            g.fillRoundedRectangle (r, 5.0f);
            g.setColour (on ? juce::Colour (0xff2a2a2e) : juce::Colour (0xff8a8a92));
            g.setFont (F (14.0f, true));
            g.drawText (keyNames[pc], r.withTrimmedBottom (8.0f).toNearestInt(), juce::Justification::centredBottom);
            if (pc == detected)
            {
                g.setColour (on ? kRed : juce::Colours::white);
                g.fillEllipse (r.getCentreX() - 5.0f, r.getBottom() - 38.0f, 10.0f, 10.0f);
            }
        }
        for (int i = 0; i < 5; ++i)
        {
            const int pc = blackPc[i];
            const bool on = isOn (pc);
            auto r = blackRect (i);
            g.setColour (on ? kRed : juce::Colour (0xff0e0e10));
            g.fillRoundedRectangle (r, 4.0f);
            g.setColour (on ? kRedDk : juce::Colour (0xff5a5a62));
            g.drawRoundedRectangle (r, 4.0f, 1.0f);
            g.setColour (on ? juce::Colours::white : juce::Colour (0xff8a8a92));
            g.setFont (F (11.0f, true));
            g.drawText (keyNames[pc], r.withTrimmedBottom (6.0f).toNearestInt(), juce::Justification::centredBottom);
            if (pc == detected)
            {
                g.setColour (juce::Colours::white);
                g.fillEllipse (r.getCentreX() - 4.0f, r.getBottom() - 28.0f, 8.0f, 8.0f);
            }
        }
    }

    void mouseDown (const juce::MouseEvent& e) override
    {
        int pc = -1;
        for (int i = 0; i < 5; ++i)
            if (blackRect (i).contains (e.position)) { pc = blackPc[i]; break; }
        if (pc < 0)
            for (int i = 0; i < 7; ++i)
                if (whiteRect (i).contains (e.position)) { pc = whitePc[i]; break; }
        if (pc < 0) return;

        if (auto* p = proc.apvts.getParameter ("n" + juce::String (pc)))
        {
            const bool on = p->getValue() > 0.5f;
            p->beginChangeGesture();
            p->setValueNotifyingHost (on ? 0.0f : 1.0f);
            p->endChangeGesture();
        }
        repaint();
    }

private:
    JstrTune& proc;
};

class JstrEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit JstrEditor (JstrTune& p) : AudioProcessorEditor (&p), proc (p), piano (p)
    {
        setSize (940, 590);
        setLookAndFeel (&look);

        look.setColour (juce::Slider::textBoxTextColourId, juce::Colour (0xffe8e8ec));
        look.setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        look.setColour (juce::Slider::textBoxBackgroundColourId, juce::Colours::transparentBlack);
        look.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2c2c31));
        look.setColour (juce::TextButton::textColourOffId, juce::Colour (0xffe8e8ec));
        look.setColour (juce::ComboBox::backgroundColourId, juce::Colour (0xff2c2c31));
        look.setColour (juce::ComboBox::textColourId, juce::Colour (0xffe8e8ec));
        look.setColour (juce::ComboBox::outlineColourId, juce::Colour (0xff4a4a50));
        look.setColour (juce::ComboBox::arrowColourId, juce::Colour (0xffe8e8ec));
        look.setColour (juce::PopupMenu::backgroundColourId, juce::Colour (0xff222226));
        look.setColour (juce::PopupMenu::textColourId, juce::Colour (0xffe8e8ec));

        auto setup = [this] (juce::Slider& s, int boxW)
        {
            s.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            s.setTextBoxStyle (juce::Slider::TextBoxBelow, false, boxW, 20);
            addAndMakeVisible (s);
        };
        auto pct = [] (juce::Slider& s)
        {
            s.textFromValueFunction = [] (double v) { return juce::String ((int) std::round (v * 100.0)) + "%"; };
            s.valueFromTextFunction = [] (const juce::String& t) { return t.getDoubleValue() / 100.0; };
        };

        setup (speed, 90); setup (amount, 90); setup (gloss, 70); setup (grit, 70); setup (mix, 70); setup (outg, 70);
        speed.setTextValueSuffix (" ms");
        outg.setTextValueSuffix (" dB");
        pct (amount); pct (gloss); pct (grit); pct (mix);

        using SAtt = juce::AudioProcessorValueTreeState::SliderAttachment;
        aSpeed  = std::make_unique<SAtt> (proc.apvts, "speed", speed);
        aAmount = std::make_unique<SAtt> (proc.apvts, "amount", amount);
        aGloss  = std::make_unique<SAtt> (proc.apvts, "gloss", gloss);
        aGrit   = std::make_unique<SAtt> (proc.apvts, "grit", grit);
        aMix    = std::make_unique<SAtt> (proc.apvts, "mix", mix);
        aOut    = std::make_unique<SAtt> (proc.apvts, "out", outg);

        stabBox.addItemList (stabNames, 1);
        addAndMakeVisible (stabBox);
        aStab = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment> (proc.apvts, "stab", stabBox);

        keyBox.addItemList (keyNames, 1);
        keyBox.setSelectedId (1, juce::dontSendNotification);
        keyBox.onChange = [this] { applyScale (lastScale); };
        addAndMakeVisible (keyBox);

        const char* names[5] = { "All", "Major", "Minor", "Pent", "Harm" };
        for (int i = 0; i < 5; ++i)
        {
            scaleBtn[i].setButtonText (names[i]);
            scaleBtn[i].onClick = [this, i] { lastScale = i; applyScale (i); };
            addAndMakeVisible (scaleBtn[i]);
        }

        addAndMakeVisible (piano);
        startTimerHz (30);
    }

    ~JstrEditor() override { stopTimer(); setLookAndFeel (nullptr); }

    void resized() override
    {
        speed.setBounds  (590, 100, 160, 190);
        amount.setBounds (760, 100, 160, 190);
        gloss.setBounds  (590, 305, 82, 115);
        grit.setBounds   (676, 305, 82, 115);
        mix.setBounds    (762, 305, 82, 115);
        outg.setBounds   (848, 305, 82, 115);
        keyBox.setBounds (30, 414, 64, 28);
        for (int i = 0; i < 5; ++i) scaleBtn[i].setBounds (102 + i * 62, 414, 58, 28);
        stabBox.setBounds (500, 414, 100, 28);
        piano.setBounds (30, 458, 880, 112);
    }

    void paint (juce::Graphics& g) override
    {
        const auto b = getLocalBounds().toFloat();
        g.setGradientFill (juce::ColourGradient (juce::Colour (0xff2c2c30), 0.0f, 0.0f,
                                                 juce::Colour (0xff0f0f11), 0.0f, b.getBottom(), false));
        g.fillAll();

        // header
        g.setColour (juce::Colour (0xff18181b));
        g.fillRect (0.0f, 0.0f, b.getWidth(), 56.0f);
        g.setColour (kRed);
        g.fillRect (0.0f, 55.0f, b.getWidth(), 2.0f);

        juce::AttributedString title;
        title.setJustification (juce::Justification::centredLeft);
        title.append ("jstr", F (30.0f, true), juce::Colours::white);
        title.append ("tune", F (30.0f, true), kRed);
        title.draw (g, juce::Rectangle<float> (26.0f, 8.0f, 360.0f, 42.0f));

        g.setColour (juce::Colour (0xff8a8a92));
        g.setFont (F (12.0f, true));
        g.drawText ("AUTO PITCH", 740, 18, 176, 20, juce::Justification::centredRight);

        // orb
        const juce::Point<float> c (295.0f, 235.0f);
        const float R = 150.0f;

        g.setGradientFill (juce::ColourGradient (kRed.withAlpha (0.16f + level * 0.15f), c.x, c.y,
                                                 juce::Colours::transparentBlack, c.x + R * 1.3f, c.y, true));
        g.fillEllipse (c.x - R * 1.3f, c.y - R * 1.3f, R * 2.6f, R * 2.6f);

        g.setGradientFill (juce::ColourGradient (juce::Colour (0xff4a4a51), c.x - R * 0.3f, c.y - R * 0.35f,
                                                 juce::Colour (0xff131315), c.x + R * 0.95f, c.y + R * 0.95f, true));
        g.fillEllipse (c.x - R, c.y - R, R * 2.0f, R * 2.0f);

        g.setColour (juce::Colours::white.withAlpha (0.85f));
        g.drawEllipse (c.x - R, c.y - R, R * 2.0f, R * 2.0f, 2.5f);

        const float rr2 = R * 0.86f + level * 8.0f;
        g.setColour (kRed.withAlpha (0.55f));
        g.drawEllipse (c.x - rr2, c.y - rr2, rr2 * 2.0f, rr2 * 2.0f, 4.0f);

        for (int i = 0; i < 40; ++i)
        {
            const float a = (float) i / 40.0f * juce::MathConstants<float>::twoPi - t * 0.3f;
            const float wob = std::sin ((float) i * 3.0f + t * 3.0f);
            const float rr = R * 0.86f + level * 8.0f + wob * (2.0f + level * 6.0f);
            const float s = 2.0f + (wob + 1.0f);
            g.setColour ((i % 2 == 0 ? kRed : juce::Colours::white).withAlpha (0.7f));
            g.fillEllipse (c.x + std::cos (a) * rr - s * 0.5f, c.y + std::sin (a) * rr - s * 0.5f, s, s);
        }

        drawJester (g, c);

        // correction marker on the outer ring
        const float ma = -juce::MathConstants<float>::halfPi + juce::jlimit (-1.5f, 1.5f, shift * 1.2f);
        g.setColour (juce::Colours::white);
        g.fillEllipse (c.x + std::cos (ma) * R - 6.0f, c.y + std::sin (ma) * R - 6.0f, 12.0f, 12.0f);

        g.setColour (juce::Colour (0xffa4a4ac));
        g.setFont (F (13.0f));
        juce::String info = "waiting for voice";
        if (midi > 0.0f)
        {
            const int pc = ((int) std::round (midi) % 12 + 12) % 12;
            info = keyNames[pc] + "   correcting " + juce::String (shift, 2) + " st";
        }
        g.drawText (info, (int) (c.x - 150.0f), (int) (c.y + R + 12.0f), 300, 20, juce::Justification::centred);

        // knob labels
        g.setColour (juce::Colour (0xffe8e8ec));
        g.setFont (F (13.0f, true));
        for (auto* s : { &speed, &amount, &gloss, &grit, &mix, &outg })
        {
            juce::String name = s == &speed ? "SPEED" : s == &amount ? "AMOUNT" : s == &gloss ? "GLOSS"
                              : s == &grit ? "GRIT" : s == &mix ? "MIX" : "OUTPUT";
            g.drawText (name, s->getX(), s->getY() - 20, s->getWidth(), 18, juce::Justification::centred);
        }

        g.setColour (juce::Colour (0xffe8e8ec));
        g.setFont (F (13.0f, true));
        g.drawText ("STABILIZER", 408, 414, 90, 28, juce::Justification::centredRight);
        g.setColour (juce::Colour (0xff8a8a92));
        g.setFont (F (12.0f));
        g.drawText ("Tap keys to turn notes on / off", 620, 414, 290, 28, juce::Justification::centredRight);
    }

private:
    void drawJester (juce::Graphics& g, juce::Point<float> c)
    {
        const float bob = std::sin (t * 2.0f) * 2.0f;
        const float wig = std::sin (t * 3.0f) * 2.5f;
        const float open = juce::jlimit (0.0f, 1.0f, level);
        const float look = juce::jlimit (-1.0f, 1.0f, shift * 1.5f);

        juce::Graphics::ScopedSaveState ss (g);
        g.addTransform (juce::AffineTransform::translation (c.x, c.y + bob));

        juce::Path leftHorn;
        leftHorn.startNewSubPath (-56.0f, -40.0f);
        leftHorn.cubicTo (-70.0f, -95.0f, -105.0f, -110.0f, -130.0f, -92.0f);
        leftHorn.cubicTo (-100.0f, -82.0f, -80.0f, -62.0f, -34.0f, -52.0f);
        leftHorn.closeSubPath();
        juce::Path rightHorn (leftHorn);
        rightHorn.applyTransform (juce::AffineTransform::scale (-1.0f, 1.0f));

        juce::Path centreHorn;
        centreHorn.startNewSubPath (-32.0f, -50.0f);
        centreHorn.cubicTo (-34.0f, -100.0f, -12.0f, -126.0f, 0.0f, -138.0f);
        centreHorn.cubicTo (12.0f, -126.0f, 34.0f, -100.0f, 32.0f, -50.0f);
        centreHorn.closeSubPath();

        g.setColour (kRed);
        g.fillPath (leftHorn);
        g.fillPath (rightHorn);
        g.setColour (juce::Colour (0xffd8d8dd));
        g.fillPath (centreHorn);
        g.setColour (juce::Colour (0xff1b1b1e));
        g.strokePath (leftHorn, juce::PathStrokeType (2.5f));
        g.strokePath (rightHorn, juce::PathStrokeType (2.5f));
        g.strokePath (centreHorn, juce::PathStrokeType (2.5f));

        // face
        g.setGradientFill (juce::ColourGradient (juce::Colours::white, -20.0f, -10.0f,
                                                 juce::Colour (0xffb4b4bb), 60.0f, 80.0f, true));
        g.fillEllipse (-58.0f, -48.0f, 116.0f, 126.0f);
        g.setColour (juce::Colour (0xff1b1b1e));
        g.drawEllipse (-58.0f, -48.0f, 116.0f, 126.0f, 2.5f);

        // hat band with diamonds
        g.setColour (kRed);
        g.fillRoundedRectangle (-58.0f, -52.0f, 116.0f, 24.0f, 6.0f);
        g.setColour (juce::Colour (0xff1b1b1e));
        g.drawRoundedRectangle (-58.0f, -52.0f, 116.0f, 24.0f, 6.0f, 2.0f);
        for (int i = 0; i < 5; ++i)
        {
            const float dx = -44.0f + (float) i * 22.0f;
            juce::Path d;
            d.addQuadrilateral (dx, -46.0f, dx + 6.0f, -40.0f, dx, -34.0f, dx - 6.0f, -40.0f);
            g.setColour (juce::Colours::white);
            g.fillPath (d);
        }

        // diamond eyes
        for (int side = -1; side <= 1; side += 2)
        {
            const float cx = (float) side * 24.0f;
            juce::Path eye;
            eye.addQuadrilateral (cx, -15.0f, cx + 18.0f, 0.0f, cx, 15.0f, cx - 18.0f, 0.0f);
            g.setColour (juce::Colours::white);
            g.fillPath (eye);
            g.setColour (kRed);
            g.strokePath (eye, juce::PathStrokeType (3.0f));
            g.setColour (juce::Colour (0xff1b1b1e));
            g.fillEllipse (cx + look * 6.0f - 5.5f, -5.5f, 11.0f, 11.0f);
        }

        // cheeks + nose
        g.setColour (kRed.withAlpha (0.45f));
        g.fillEllipse (-48.0f, 18.0f, 14.0f, 14.0f);
        g.fillEllipse (34.0f, 18.0f, 14.0f, 14.0f);
        g.setColour (kRed);
        g.fillEllipse (-5.0f, 17.0f, 10.0f, 10.0f);

        // mouth, opens with your voice
        juce::Path mouth;
        mouth.startNewSubPath (-32.0f, 40.0f);
        mouth.quadraticTo (0.0f, 50.0f, 32.0f, 40.0f);
        mouth.quadraticTo (0.0f, 58.0f + open * 28.0f, -32.0f, 40.0f);
        mouth.closeSubPath();
        g.setColour (kRedDk);
        g.fillPath (mouth);
        g.setColour (juce::Colour (0xff1b1b1e));
        g.strokePath (mouth, juce::PathStrokeType (2.2f));

        // bells
        g.setColour (juce::Colours::white);
        g.fillEllipse (-130.0f + wig - 7.0f, -92.0f - 7.0f, 14.0f, 14.0f);
        g.fillEllipse (130.0f - wig - 7.0f, -92.0f - 7.0f, 14.0f, 14.0f);
        g.fillEllipse (wig - 7.0f, -140.0f - 7.0f, 14.0f, 14.0f);
        g.setColour (juce::Colour (0xff1b1b1e));
        g.drawEllipse (-130.0f + wig - 7.0f, -92.0f - 7.0f, 14.0f, 14.0f, 1.5f);
        g.drawEllipse (130.0f - wig - 7.0f, -92.0f - 7.0f, 14.0f, 14.0f, 1.5f);
        g.drawEllipse (wig - 7.0f, -140.0f - 7.0f, 14.0f, 14.0f, 1.5f);
    }

    void timerCallback() override
    {
        t += 1.0f / 30.0f;
        const float lv = juce::jlimit (0.0f, 1.0f, proc.uiLevel.load() * 4.0f);
        level += 0.3f * (lv - level);
        midi = proc.uiMidi.load();
        shift += 0.3f * (proc.uiShift.load() - shift);
        piano.detected = midi > 0.0f ? (((int) std::round (midi)) % 12 + 12) % 12 : -1;
        piano.repaint();
        repaint (0, 56, getWidth(), 354);
    }

    void applyScale (int s)
    {
        const int root = juce::jmax (0, keyBox.getSelectedId() - 1);
        for (int pc = 0; pc < 12; ++pc)
        {
            const int deg = ((pc - root) % 12 + 12) % 12;
            if (auto* p = proc.apvts.getParameter ("n" + juce::String (pc)))
            {
                p->beginChangeGesture();
                p->setValueNotifyingHost (inScale (s, deg) ? 1.0f : 0.0f);
                p->endChangeGesture();
            }
        }
        piano.repaint();
    }

    JstrTune& proc;
    JstrLook look;
    juce::Slider speed, amount, gloss, grit, mix, outg;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> aSpeed, aAmount, aGloss, aGrit, aMix, aOut;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> aStab;
    juce::ComboBox keyBox, stabBox;
    juce::TextButton scaleBtn[5];
    JstrPiano piano;
    int lastScale = 0;
    float t = 0.0f, level = 0.0f, midi = 0.0f, shift = 0.0f;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (JstrEditor)
};

juce::AudioProcessorEditor* JstrTune::createEditor() { return new JstrEditor (*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new JstrTune(); }

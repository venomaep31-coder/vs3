#include <JuceHeader.h>
#include "DSP.h"
using APVTS = juce::AudioProcessorValueTreeState;
static const char* BK[] = { "on","type","chan","f","g","q","dyn","boost","thr","ratio" };
static const char* GK[] = { "mode","mid","high","drive","tone","cmix","post","in","out","mix","auto","lim" };
static juce::String bid (int b, int k) { return "b" + juce::String (b) + BK[k]; }

struct VokalEQ : juce::AudioProcessor
{
    APVTS apvts { *this, nullptr, "STATE2", layout() };
    std::vector<float> capture; std::atomic<int> pos { 0 }; std::atomic<bool> rec { false };
    std::array<std::atomic<float>, 2048> pre {}, post {}; int rp = 0;
    double sr = 48000; int maxBlock = 512;
    vdsp::DynBand bands[8]; vdsp::Color color[2];
    std::unique_ptr<juce::dsp::Oversampling<float>> os;
    juce::dsp::DelayLine<float, juce::dsp::DelayLineInterpolationTypes::None> delay { 4096 };
    juce::AudioBuffer<float> dry;
    float eIn = 0, eOut = 0, ag = 1, lim = 1;

    VokalEQ() : AudioProcessor (BusesProperties().withInput ("In", juce::AudioChannelSet::stereo(), true)
                                                 .withOutput ("Out", juce::AudioChannelSet::stereo(), true)) {}
    static APVTS::ParameterLayout layout()
    {
        APVTS::ParameterLayout l;
        auto F = [&l] (juce::String id, float lo, float hi, float def, float centre = 0) {
            juce::NormalisableRange<float> r (lo, hi);
            if (centre > 0) r.setSkewForCentre (centre);
            l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { id, 1 }, id, r, def)); };
        auto C = [&l] (juce::String id, juce::StringArray s, int def) {
            l.add (std::make_unique<juce::AudioParameterChoice> (juce::ParameterID { id, 1 }, id, s, def)); };
        const float freq[] = { 80, 160, 300, 1000, 6500, 3500, 10000, 20000 };
        const int type[] = { 3, 1, 0, 0, 0, 0, 2, 4 };
        for (int b = 0; b < 8; ++b) {
            C (bid (b,0), { "Off", "On" }, b != 7);
            C (bid (b,1), { "Bell", "Low Shelf", "High Shelf", "High Pass", "Low Pass", "Notch" }, type[b]);
            C (bid (b,2), { "Stereo", "Mid", "Side" }, 0);
            F (bid (b,3), 20, 20000, freq[b], 1000); F (bid (b,4), -18, 18, 0); F (bid (b,5), .3f, 12, .71f, 1);
            C (bid (b,6), { "Static", "Dynamic" }, 0); C (bid (b,7), { "Cut", "Boost" }, 0);
            F (bid (b,8), -60, 0, -24); F (bid (b,9), 1, 10, 3);
        }
        C ("mode", { "Warm Tape", "Tube", "Soft Clip", "Fuzz" }, 0);
        F ("mid", 0, 1, 0); F ("high", 0, 1, 0); F ("drive", 0, 1, 0); F ("tone", 0, 1, 1); F ("cmix", 0, 1, 1);
        C ("post", { "Color Pre-EQ", "Color Post-EQ" }, 1);
        F ("in", -18, 18, 0); F ("out", -18, 18, 0); F ("mix", 0, 1, 1);
        C ("auto", { "AutoGain Off", "AutoGain On" }, 0); C ("lim", { "Limiter Off", "Limiter On" }, 1);
        return l;
    }
    float v (const juce::String& id) const { return apvts.getRawParameterValue (id)->load(); }
    vdsp::BandParams band (int b) const
    {
        auto x = [&] (int k) { return v (bid (b, k)); };
        return { x(0) > .5f, x(6) > .5f, x(7) > .5f, (vdsp::Type) (int) x(1), (vdsp::Chan) (int) x(2),
                 x(3), x(4), x(5), x(8), x(9) };
    }
    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        auto o = l.getMainOutputChannelSet();
        return o == l.getMainInputChannelSet() && (o.size() == 1 || o.size() == 2);
    }
    void prepareToPlay (double rate, int block) override
    {
        rec = false; sr = rate; maxBlock = block; pos = 0;
        capture.assign ((size_t) (rate * 6), 0.f);
        const auto ch = (juce::uint32) getTotalNumOutputChannels();
        os = std::make_unique<juce::dsp::Oversampling<float>> (ch, 2,
                 juce::dsp::Oversampling<float>::filterHalfBandPolyphaseIIR, true, true);
        os->initProcessing ((size_t) block);
        setLatencySamples ((int) os->getLatencyInSamples());
        delay.prepare ({ rate, (juce::uint32) block, ch });
        delay.setDelay ((float) getLatencySamples());
        dry.setSize ((int) ch, block);
        for (auto& b : bands) b.prepare ((float) rate);
        for (auto& c : color) c.prepare ((float) rate * 4);
        eIn = eOut = 0; ag = lim = 1;
    }
    void releaseResources() override {}

    void colorStage (juce::dsp::AudioBlock<float> block)
    {
        auto up = os->processSamplesUp (block);
        for (size_t c = 0; c < up.getNumChannels(); ++c) {
            color[c].update ({ (vdsp::Mode) (int) v ("mode"), v ("mid"), v ("high"), v ("drive"), v ("tone"), v ("cmix") });
            auto* d = up.getChannelPointer (c);
            for (size_t i = 0; i < up.getNumSamples(); ++i) d[i] = color[c].run (d[i]);
        }
        os->processSamplesDown (block);
    }
    void processBlock (juce::AudioBuffer<float>& buf, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals nd;
        for (int s = 0; s < buf.getNumSamples(); s += maxBlock) {
            juce::AudioBuffer<float> part (buf.getArrayOfWritePointers(), buf.getNumChannels(), s,
                                           juce::jmin (maxBlock, buf.getNumSamples() - s));
            process (part);
        }
    }
    void process (juce::AudioBuffer<float>& buf)
    {
        const int n = buf.getNumSamples(), ch = buf.getNumChannels();
        if (rec) {
            int w = pos;
            for (int i = 0; i < n && w < (int) capture.size(); ++i, ++w)
                capture[(size_t) w] = .5f * (buf.getSample (0, i) + buf.getSample (ch - 1, i));
            pos = w;
            if (w >= (int) capture.size()) rec = false;
        }
        for (int c = 0; c < ch; ++c)
            for (int i = 0; i < n; ++i) { delay.pushSample (c, buf.getSample (c, i)); dry.setSample (c, i, delay.popSample (c)); }
        buf.applyGain (juce::Decibels::decibelsToGain (v ("in")));
        int w = rp;
        for (int i = 0; i < n; ++i) pre[(size_t) ((w + i) & 2047)] = buf.getSample (0, i);

        for (int b = 0; b < 8; ++b) bands[b].p = band (b);
        juce::dsp::AudioBlock<float> block (buf);
        const bool isPost = v ("post") > .5f;
        if (! isPost) colorStage (block);
        auto* L = buf.getWritePointer (0); auto* R = ch > 1 ? buf.getWritePointer (1) : nullptr;
        for (int i = 0; i < n; ++i) {
            float m = R ? .5f * (L[i] + R[i]) : L[i], s = R ? .5f * (L[i] - R[i]) : 0.f;
            for (auto& b : bands) b.run (m, s);
            L[i] = m + s; if (R) R[i] = m - s;
        }
        if (isPost) colorStage (block);

        const float k = 1 - std::exp (-n / (float) (.4 * sr));
        const float i2 = dry.getRMSLevel (0, 0, n), o2 = buf.getRMSLevel (0, 0, n);
        if (i2 > .003f) { eIn += k * (i2 * i2 - eIn); eOut += k * (o2 * o2 - eOut); }
        const float target = v ("auto") > .5f ? juce::jlimit (.25f, 4.f, std::sqrt ((eIn + 1e-9f) / (eOut + 1e-9f))) : 1.f;
        const float next = ag + k * (target - ag);
        buf.applyGainRamp (0, n, ag, next); ag = next;

        const float mix = v ("mix"), out = juce::Decibels::decibelsToGain (v ("out"));
        const float rel = 1 - std::exp (-1 / (float) (.1 * sr));
        const bool limit = v ("lim") > .5f;
        for (int i = 0; i < n; ++i) {
            float peak = 0;
            for (int c = 0; c < ch; ++c) {
                float x = (dry.getSample (c, i) * (1 - mix) + buf.getSample (c, i) * mix) * out;
                buf.setSample (c, i, x); peak = juce::jmax (peak, std::abs (x));
            }
            const float need = limit && peak > .891f ? .891f / peak : 1.f;   // -1 dBFS
            lim = need < lim ? need : lim + rel * (need - lim);
            for (int c = 0; c < ch; ++c) buf.setSample (c, i, buf.getSample (c, i) * lim);
            post[(size_t) ((w + i) & 2047)] = buf.getSample (0, i);
        }
        rp = (w + n) & 2047;
    }
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "VokalEQ"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock& m) override
    { if (auto x = apvts.copyState().createXml()) copyXmlToBinary (*x, m); }
    void setStateInformation (const void* d, int size) override
    { if (auto x = getXmlFromBinary (d, size)) apvts.replaceState (juce::ValueTree::fromXml (*x)); }
};

struct Editor : juce::AudioProcessorEditor, private juce::Timer
{
    VokalEQ& p;
    struct Knob { juce::Slider s; juce::Label l; std::unique_ptr<APVTS::SliderAttachment> a; };
    struct Box  { juce::ComboBox c; std::unique_ptr<APVTS::ComboBoxAttachment> a; };
    Knob knob[13]; Box box[9];
    juce::TextButton scan { "ANALYZE VOCAL" }, prof[3], sel[8];
    std::vector<vdsp::Profile> result;
    std::map<juce::String, float> slot[3];
    int cur = 2, active = -1; bool waiting = false;
    float specA[1024] {}, specB[1024] {};
    const juce::Rectangle<float> gr { 10, 50, 940, 300 };
    const juce::Colour pink { 0xffff2d87 };

    float fx (float f) const { return gr.getX() + gr.getWidth() * std::log (f / 20) / std::log (1000.f); }
    float xf (float x) const { return 20 * std::pow (1000.f, juce::jlimit (0.f, 1.f, (x - gr.getX()) / gr.getWidth())); }
    float dy (float db) const { return gr.getCentreY() - db / 24 * gr.getHeight() * .5f; }
    void set (const juce::String& id, float val)
    { auto* q = p.apvts.getParameter (id); q->setValueNotifyingHost (q->convertTo0to1 (val)); }

    void attach (Knob& k, const juce::String& id, const juce::String& name)
    {
        k.a.reset(); k.a = std::make_unique<APVTS::SliderAttachment> (p.apvts, id, k.s);
        k.s.textFromValueFunction = [] (double v) { return juce::String (v, std::abs (v) < 100 ? 2 : 0); };
        k.s.updateText(); k.l.setText (name, juce::dontSendNotification);
    }
    void attach (Box& b, const juce::String& id)
    {
        b.a.reset(); b.c.clear (juce::dontSendNotification);
        b.c.addItemList (static_cast<juce::AudioParameterChoice*> (p.apvts.getParameter (id))->choices, 1);
        b.a = std::make_unique<APVTS::ComboBoxAttachment> (p.apvts, id, b.c);
    }
    void select (int b)
    {
        cur = b;
        const int kk[] = { 3, 4, 5, 8, 9 }, bk[] = { 0, 1, 2, 6, 7 };
        const char* nm[] = { "Freq", "Gain", "Q", "Threshold", "Ratio" };
        for (int i = 0; i < 5; ++i) attach (knob[i], bid (b, kk[i]), nm[i]);
        for (int i = 0; i < 5; ++i) attach (box[i], bid (b, bk[i]));
        for (int i = 0; i < 8; ++i) sel[i].setToggleState (i == b, juce::dontSendNotification);
    }
    static std::vector<juce::String> profileIds()
    {
        std::vector<juce::String> ids;
        for (int b = 0; b < 8; ++b) for (int k = 0; k < 10; ++k) ids.push_back (bid (b, k));
        for (int i = 0; i < 6; ++i) ids.push_back (GK[i]);
        return ids;
    }
    void choose (int i)   // ince ayarlar profil degistirirken saklanir
    {
        if (active >= 0) for (auto& id : profileIds()) slot[active][id] = p.v (id);
        for (auto& kv : slot[i]) set (kv.first, kv.second);
        active = i;
        for (int j = 0; j < 3; ++j) prof[j].setToggleState (j == i, juce::dontSendNotification);
    }
    void finish()
    {
        result = vdsp::analyse (p.capture, (float) p.sr);
        scan.setButtonText (result.empty() ? "SES YOK - TEKRAR" : "TEKRAR ANALIZ");
        if (result.empty()) return;
        for (int i = 0; i < 3; ++i) {
            auto& r = result[(size_t) i]; auto& m = slot[i];
            for (int b = 0; b < 8; ++b) {
                auto& q = r.band[(size_t) b];
                const float val[] = { (float) q.on, (float) q.type, (float) q.chan, q.freq, q.gain, q.q,
                                      (float) q.dyn, (float) q.boost, q.thr + p.v ("in"), q.ratio };
                for (int k = 0; k < 10; ++k) m[bid (b, k)] = val[k];
            }
            auto& c = r.color;
            const float cv[] = { (float) c.mode, c.midAir, c.highAir, c.drive, c.tone, c.mix };
            for (int k = 0; k < 6; ++k) m[GK[k]] = cv[k];
            prof[i].setEnabled (true);
        }
        active = -1; choose (0);
    }
    explicit Editor (VokalEQ& proc) : AudioProcessorEditor (proc), p (proc)
    {
        for (auto& k : knob) {
            k.s.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            k.s.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 66, 18);
            k.s.setColour (juce::Slider::rotarySliderFillColourId, pink);
            k.l.setJustificationType (juce::Justification::centred);
            addAndMakeVisible (k.s); addAndMakeVisible (k.l);
        }
        for (auto& b : box) addAndMakeVisible (b.c);
        auto button = [this] (juce::TextButton& b, juce::String t) {
            b.setButtonText (t); b.setColour (juce::TextButton::buttonOnColourId, pink); addAndMakeVisible (b); };
        for (int i = 0; i < 8; ++i) {
            button (sel[i], "BAND " + juce::String (i + 1)); sel[i].onClick = [this, i] { select (i); };
            sel[i].setBounds (10 + i * 118, 358, 112, 26);
        }
        const char* pn[] = { "A: Clean", "B: Bright", "C: Warm" };
        for (int i = 0; i < 3; ++i) {
            button (prof[i], pn[i]); prof[i].setEnabled (false); prof[i].onClick = [this, i] { choose (i); };
            prof[i].setBounds (650 + i * 101, 12, 98, 28);
        }
        button (scan, "ANALYZE VOCAL"); scan.setBounds (440, 12, 200, 28);
        scan.onClick = [this] { if (! p.rec && ! p.capture.empty()) { p.pos = 0; p.rec = true; waiting = true; } };
        for (int i = 0; i < 5; ++i) box[i].c.setBounds (10 + i * 118, 392, 112, 24);
        const char* ids[] = { "mid", "high", "drive", "tone", "cmix", "in", "out", "mix" };
        const char* nm[]  = { "Mid Air", "High Air", "Drive", "Tone", "Drive Mix", "Input", "Output", "Mix" };
        for (int i = 0; i < 8; ++i) attach (knob[5 + i], ids[i], nm[i]);
        for (int i = 0; i < 13; ++i) {
            const int x = i < 5 ? 600 + i * 72 : 10 + (i - 5) * 92, y = i < 5 ? 392 : 488;
            knob[i].l.setBounds (x, y, 70, 18); knob[i].s.setBounds (x, y + 18, 70, 74);
        }
        const char* g[] = { "mode", "post", "auto", "lim" };
        for (int i = 0; i < 4; ++i) { attach (box[5 + i], g[i]); box[5 + i].c.setBounds (760, 486 + i * 28, 190, 24); }
        select (2); setSize (960, 600); startTimerHz (30);
    }
    void spectrum (std::array<std::atomic<float>, 2048>& ring, float* out)
    {
        std::vector<float> d (4096); const int w = p.rp;
        for (int i = 0; i < 2048; ++i)
            d[(size_t) i] = ring[(size_t) ((w + i) & 2047)].load() * (.5f - .5f * std::cos (i * vdsp::PI / 1024));
        juce::dsp::FFT (11).performFrequencyOnlyForwardTransform (d.data());
        for (int i = 0; i < 1024; ++i) out[i] = juce::jmax (vdsp::lin2db (d[(size_t) i] / 512), out[i] - 3);
    }
    void timerCallback() override
    {
        spectrum (p.pre, specA); spectrum (p.post, specB);
        if (waiting && p.rec) scan.setButtonText ("DINLIYOR %" + juce::String (100 * p.pos.load() / (int) p.capture.size()));
        else if (waiting) { waiting = false; finish(); }
        repaint();
    }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff0c1530));
        g.setColour (pink); g.setFont (24.f); g.drawText ("EQ METREAL", 14, 10, 300, 30, juce::Justification::left);
        g.setColour (juce::Colour (0xff17223f)); g.fillRect (gr);
        vdsp::SVF f[8]; vdsp::BandParams bp[8];
        for (int b = 0; b < 8; ++b) { bp[b] = p.band (b); f[b].set (bp[b].type, (float) p.sr, bp[b].freq, bp[b].q, bp[b].gain); }
        juce::Path curve, a, z;
        for (float x = gr.getX(); x <= gr.getRight(); x += 2) {
            const float hz = juce::jmin (xf (x), (float) p.sr * .45f);
            double db = 0;
            for (int b = 0; b < 8; ++b) if (bp[b].on) {
                auto& s = f[b]; const double gg = s.a2 / s.a1, k = (1 / s.a1 - 1) / gg - gg;
                const std::complex<double> j (0, std::tan (vdsp::PI * hz / p.sr) / gg);
                db += 20 * std::log10 (std::abs ((double) s.m0 + ((double) s.m1 * j + (double) s.m2) / (j * j + k * j + 1.0)) + 1e-6);
            }
            const int bin = juce::jlimit (0, 1023, (int) (hz * 2048 / p.sr));
            auto sy = [&] (float d) { return juce::jmap (juce::jlimit (-90.f, 0.f, d), -90.f, 0.f, gr.getBottom(), gr.getY()); };
            const float y = dy (juce::jlimit (-24.f, 24.f, (float) db));
            if (x == gr.getX()) { curve.startNewSubPath (x, y); a.startNewSubPath (x, sy (specA[bin])); z.startNewSubPath (x, sy (specB[bin])); }
            else { curve.lineTo (x, y); a.lineTo (x, sy (specA[bin])); z.lineTo (x, sy (specB[bin])); }
        }
        g.setColour (juce::Colours::grey);        g.strokePath (a, juce::PathStrokeType (1.f));
        g.setColour (juce::Colours::deepskyblue); g.strokePath (z, juce::PathStrokeType (1.f));
        g.setColour (pink);                       g.strokePath (curve, juce::PathStrokeType (2.5f));
        for (int b = 0; b < 8; ++b) if (bp[b].on) {
            g.setColour (b == cur ? juce::Colours::white : pink);
            g.fillEllipse (fx (bp[b].freq) - 6, dy (bp[b].gain) - 6, 12, 12);
        }
    }
    void mouseDown (const juce::MouseEvent& e) override
    {
        for (int b = 0; b < 8; ++b)
            if (e.position.getDistanceFrom ({ fx (p.v (bid (b, 3))), dy (p.v (bid (b, 4))) }) < 10) select (b);
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (! gr.contains (e.mouseDownPosition)) return;
        set (bid (cur, 3), xf (e.position.x));
        set (bid (cur, 4), juce::jlimit (-18.f, 18.f, (gr.getCentreY() - e.position.y) / gr.getHeight() * 48));
    }
};
juce::AudioProcessorEditor* VokalEQ::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new VokalEQ(); }

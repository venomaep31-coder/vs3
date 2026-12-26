#include <JuceHeader.h>
using APVTS = juce::AudioProcessorValueTreeState;
using Coef  = juce::dsp::IIR::Coefficients<float>;
using Make  = juce::dsp::IIR::ArrayCoefficients<float>;
using Band  = juce::dsp::ProcessorDuplicator<juce::dsp::IIR::Filter<float>, Coef>;
constexpr int NB = 7;   // HP, low shelf, 3 bell, high shelf, LP
static const float defF[NB] = { 20, 150, 350, 3500, 6500, 10000, 20000 };
static juce::String bid (int b, const char* s) { return "b" + juce::String (b) + s; }

static std::array<float, 6> design (int b, double sr, float f, float g, float q)
{
    f = juce::jmin (f, (float) sr * 0.45f);
    const float G = juce::Decibels::decibelsToGain (g);
    if (b == 0) return Make::makeHighPass (sr, f, q);
    if (b == 1) return Make::makeLowShelf (sr, f, q, G);
    if (b == 5) return Make::makeHighShelf (sr, f, q, G);
    if (b == 6) return Make::makeLowPass (sr, f, q);
    return Make::makePeakFilter (sr, f, q, G);
}
class VokalEQ : public juce::AudioProcessor
{
public:
    APVTS apvts { *this, nullptr, "STATE", layout() };

    // Analiz tamponu: ses thread'i yazar, arayuz okur
    std::vector<float> capture;
    std::atomic<int>  pos { 0 };
    std::atomic<bool> recording { false };
    double sr = 44100.0;

    VokalEQ() : AudioProcessor (BusesProperties()
        .withInput  ("In",  juce::AudioChannelSet::stereo(), true)
        .withOutput ("Out", juce::AudioChannelSet::stereo(), true)) {}

    std::array<std::atomic<float>, 4096> ring {};
    std::atomic<int> ringPos { 0 };
    std::atomic<float> inPeak { 0 }, outPeak { 0 };

    static APVTS::ParameterLayout layout()
    {
        APVTS::ParameterLayout l;
        auto add = [&l] (juce::String id, float lo, float hi, float def, float centre = 0)
        {
            juce::NormalisableRange<float> r (lo, hi, 0.01f);
            if (centre > 0) r.setSkewForCentre (centre);
            l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { id, 1 }, id, r, def));
        };
        for (int b = 0; b < NB; ++b)
        {
            add (bid (b, "f"), 20, 20000, defF[b], 1000);
            add (bid (b, "g"), -18, 18, 0);
            add (bid (b, "q"), 0.3f, 8, 0.71f, 1);
        }
        add ("air", 0, 100, 0); add ("dist", 0, 100, 0); add ("mode", 0, 1, 1); add ("out", -18, 18, 0);
        return l;
    }
    float v (const juce::String& id) const { return apvts.getRawParameterValue (id)->load(); }
    bool isBusesLayoutSupported (const BusesLayout& b) const override
    {
        auto out = b.getMainOutputChannelSet();
        return out == b.getMainInputChannelSet()
            && (out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo());
    }

    void prepareToPlay (double rate, int block) override
    {
        recording = false;
        sr = rate;
        capture.assign ((size_t) (rate * 8.0), 0.0f);
        pos = 0;
        auto ch = (juce::uint32) getTotalNumOutputChannels();
        juce::dsp::ProcessSpec spec { rate, (juce::uint32) block, ch };
        update();
        for (auto& f : bands) f.prepare (spec);
        dc.prepare (spec);
        os = std::make_unique<juce::dsp::Oversampling<float>> (ch, 2,
                juce::dsp::Oversampling<float>::filterHalfBandPolyphaseIIR, true, true);
        os->initProcessing ((size_t) block);
        setLatencySamples ((int) os->getLatencyInSamples());
        for (int c = 0; c < 2; ++c)
        {
            midHP[c].coefficients  = Coef::makeHighPass (rate * 4, 3000.0f);
            highHP[c].coefficients = Coef::makeHighPass (rate * 4, 9000.0f);
            midHP[c].reset(); highHP[c].reset();
        }
        gain.prepare (spec);
        gain.setRampDurationSeconds (0.03);
    }
    void releaseResources() override {}

    void update()
    {
        for (int b = 0; b < NB; ++b)
            *bands[b].state = design (b, sr, v (bid (b, "f")), v (bid (b, "g")), v (bid (b, "q")));
        *dc.state = Make::makeHighPass (sr, 10.0f);
    }

    void processBlock (juce::AudioBuffer<float>& buf, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int n = buf.getNumSamples(), ch = buf.getNumChannels();

        if (recording.load (std::memory_order_acquire))
        {
            int w = pos.load();
            for (int i = 0; i < n && w < (int) capture.size(); ++i, ++w)
            {
                float s = 0;
                for (int c = 0; c < ch; ++c) s += buf.getSample (c, i);
                capture[(size_t) w] = s / (float) ch;
            }
            pos.store (w);
            if (w >= (int) capture.size()) recording.store (false, std::memory_order_release);
        }

        inPeak = buf.getMagnitude (0, n);
        update();
        juce::dsp::AudioBlock<float> block (buf);
        juce::dsp::ProcessContextReplacing<float> ctx (block);
        for (auto& f : bands) f.process (ctx);

        // Renk bolumu: 4x oversampling ile (aliasing azalsin)
        const bool sat = v ("mode") > 0.5f;
        const float amt = v ("dist") * 0.01f;
        const float drive = sat ? amt : 0.0f, dist = sat ? 0.0f : amt;
        const float air = v ("air") * 0.01f, mid = air * 0.5f;
        const float k = 1.0f + drive * 9.0f, comp = std::pow (k, -0.6f);
        auto up = os->processSamplesUp (block);
        for (size_t c = 0; c < up.getNumChannels(); ++c)
        {
            auto* d = up.getChannelPointer (c);
            for (size_t i = 0; i < up.getNumSamples(); ++i)
            {
                float x = d[i];
                x += drive * (std::tanh (k * x) * comp - x);
                float clip = juce::jlimit (-0.4f, 0.5f, x * (1.0f + dist * 30.0f)) / (1.0f + dist * 2.0f);
                x += dist * (clip - x);
                const float m = midHP[c].processSample (x), h = highHP[c].processSample (x);
                x += mid * (0.6f * m + 0.3f * std::tanh (3.0f * m))
                   + air * (1.2f * h + 0.5f * std::tanh (4.0f * h));
                d[i] = x;
            }
        }
        os->processSamplesDown (block);
        dc.process (ctx);
        gain.setGainDecibels (v ("out"));
        gain.process (ctx);
        outPeak = buf.getMagnitude (0, n);
        int w = ringPos.load();
        for (int i = 0; i < n; ++i, w = (w + 1) & 4095) ring[(size_t) w] = buf.getSample (0, i);
        ringPos = w;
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
    {
        if (auto xml = apvts.copyState().createXml()) copyXmlToBinary (*xml, m);
    }
    void setStateInformation (const void* d, int size) override
    {
        if (auto xml = getXmlFromBinary (d, size)) apvts.replaceState (juce::ValueTree::fromXml (*xml));
    }

private:
    Band bands[NB], dc;
    juce::dsp::IIR::Filter<float> midHP[2], highHP[2];
    std::unique_ptr<juce::dsp::Oversampling<float>> os;
    juce::dsp::Gain<float> gain;
};

struct Analysis { float hpf, body, mudF, mud, pres, harsh, high; bool ok = false; };

static Analysis analyse (const std::vector<float>& x, double sr)
{
    constexpr int N = 4096;
    juce::dsp::FFT fft (12);
    juce::dsp::WindowingFunction<float> win (N, juce::dsp::WindowingFunction<float>::hann, false);
    std::vector<float> f (2 * N);
    std::vector<double> power (N / 2, 0.0);
    int frames = 0;
    for (size_t s = 0; s + N <= x.size(); s += N / 2)
    {
        double e = 0;
        for (int i = 0; i < N; ++i) e += x[s + i] * x[s + i];
        if (std::sqrt (e / N) < 0.01) continue;   // sessiz kisimlari atla (-40 dB)
        std::fill (f.begin(), f.end(), 0.0f);
        std::copy (x.begin() + s, x.begin() + s + N, f.begin());
        win.multiplyWithWindowingTable (f.data(), N);
        fft.performFrequencyOnlyForwardTransform (f.data());
        for (int i = 0; i < N / 2; ++i) power[i] += f[i] * f[i];
        ++frames;
    }
    Analysis a {};
    if (frames < 10) return a;

    const double hz = sr / N;
    auto level = [&] (double lo, double hi)
    {
        double sum = 0; int n = 0;
        for (int i = (int) (lo / hz); i <= (int) (hi / hz) && i < N / 2; ++i, ++n) sum += power[i];
        return (float) (10.0 * std::log10 (sum / juce::jmax (1, n) + 1e-12));
    };
    const float ref = level (500, 2000);
    // En pes belirgin tepe = yaklasik temel frekans
    double peak = 0;
    for (int i = (int) (70 / hz); i < (int) (400 / hz); ++i) peak = juce::jmax (peak, power[i]);
    double f0 = 120;
    for (int i = (int) (70 / hz); i < (int) (400 / hz); ++i)
        if (power[i] > peak * 0.25 && power[i] >= power[i - 1] && power[i] >= power[i + 1]) { f0 = i * hz; break; }

    double mudBest = 0;
    for (int i = (int) (220 / hz); i < (int) (550 / hz); ++i)
        if (power[i] > mudBest) { mudBest = power[i]; a.mudF = (float) (i * hz); }

    // Hedefler: orta banda gore tipik vokal dengesi (sezgisel degerler)
    auto fix = [] (float target, float actual, float lo, float hi)
    { return juce::jlimit (lo, hi, (target - actual) * 0.4f); };
    a.hpf   = juce::jlimit (60.0f, 180.0f, (float) f0 * 0.75f);
    a.body  = fix (2.0f,   level (120, 220)     - ref, -4, 3);
    a.mud   = fix (3.0f,   level (250, 500)     - ref, -5, 1);
    a.pres  = fix (-9.0f,  level (2000, 5000)   - ref, -3, 4);
    a.harsh = fix (-16.0f, level (5000, 8000)   - ref, -5, 0);
    a.high  = fix (-24.0f, level (10000, 16000) - ref, -3, 4);
    a.ok = true;
    return a;
}

//==============================================================================
static const juce::Colour pink (0xffff2d87), bg (0xff0c1530), panel (0xff17223f);

struct Look : juce::LookAndFeel_V4
{
    Look()
    {
        setColour (juce::Slider::textBoxTextColourId, juce::Colours::white);
        setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
    }
    void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                           float a0, float a1, juce::Slider&) override
    {
        auto r = juce::Rectangle<int> (x, y, w, h).toFloat();
        const auto c = r.getCentre();
        const float R = juce::jmin (r.getWidth(), r.getHeight()) * 0.5f - 3, ang = a0 + pos * (a1 - a0);
        juce::Path arc; arc.addCentredArc (c.x, c.y, R, R, 0, a0, ang, true);
        g.setColour (pink); g.strokePath (arc, juce::PathStrokeType (3.0f));
        g.setColour (juce::Colour (0xffe8eaf2)); g.fillEllipse (c.x - R + 5, c.y - R + 5, 2 * R - 10, 2 * R - 10);
        g.setColour (pink); g.drawLine ({ c, c.getPointOnCircumference (R - 7, ang) }, 2.5f);
    }
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
    VokalEQ& p;
    Look look;
    juce::Slider k[6];   // freq, gain, q, air, dist, out
    std::unique_ptr<APVTS::SliderAttachment> att[6];
    juce::TextButton scan { "ANALYZE VOCAL" }, typeA { "TYPE A" }, typeB { "TYPE B" }, mode, sel[NB];
    Analysis res;
    int band = 2, drag = -1;
    bool waiting = false;
    float spec[1024] {}, mIn = 0, mOut = 0;
    const juce::Rectangle<float> gr { 14, 58, 892, 390 };

    float fx (float f) const { return gr.getX() + gr.getWidth() * std::log (f / 20.0f) / std::log (1000.0f); }
    float xf (float x) const { return 20.0f * std::pow (1000.0f, juce::jlimit (0.0f, 1.0f, (x - gr.getX()) / gr.getWidth())); }
    float dy (float db) const { return gr.getCentreY() - db / 24.0f * gr.getHeight() * 0.5f; }
    juce::Point<float> node (int b) const
    {
        return { fx (p.v (bid (b, "f"))), dy (b == 0 || b == 6 ? 0.0f : p.v (bid (b, "g"))) };
    }
    void set (const juce::String& id, float value)
    {
        auto* q = p.apvts.getParameter (id);
        q->setValueNotifyingHost (q->convertTo0to1 (value));
    }
    void attach (int i, const juce::String& id)
    {
        att[i].reset();
        att[i] = std::make_unique<APVTS::SliderAttachment> (p.apvts, id, k[i]);
        k[i].textFromValueFunction = [i] (double val)
        {
            static const char* unit[] = { " Hz", " dB", "", "%", "%", " dB" };
            return juce::String (val, i == 1 || i == 2 || i == 5 ? 2 : 0) + unit[i];
        };
        k[i].updateText();
    }
    void select (int b)
    {
        band = b;
        const char* s[] = { "f", "g", "q" };
        for (int i = 0; i < 3; ++i) attach (i, bid (b, s[i]));
        k[1].setEnabled (b != 0 && b != 6);
        for (int i = 0; i < NB; ++i) sel[i].setToggleState (i == b, juce::dontSendNotification);
    }
    void apply (bool bright)
    {
        const float x = bright ? 1.0f : 0.0f;
        const float f[] = { res.hpf, 150, res.mudF, 3500, 6500, 10000, 20000 };
        const float g[] = { 0, res.body, res.mud, res.pres + 1.5f * x, res.harsh, res.high + x, 0 };
        for (int b = 0; b < NB; ++b)
        {
            set (bid (b, "f"), f[b]); set (bid (b, "g"), g[b]);
            set (bid (b, "q"), b == 4 ? 2.5f : (b == 2 || b == 3 ? 1.0f : 0.71f));
        }
        set ("air", bright ? 40.0f : 12.0f); set ("dist", bright ? 20.0f : 8.0f); set ("mode", 1);
        typeA.setToggleState (! bright, juce::dontSendNotification);
        typeB.setToggleState (bright, juce::dontSendNotification);
    }
    void timerCallback() override
    {
        std::vector<float> d (4096);
        const int w = p.ringPos.load();
        for (int i = 0; i < 2048; ++i) d[(size_t) i] = p.ring[(size_t) ((w + 2048 + i) & 4095)].load();
        juce::dsp::WindowingFunction<float> (2048, juce::dsp::WindowingFunction<float>::hann, false)
            .multiplyWithWindowingTable (d.data(), 2048);
        juce::dsp::FFT (11).performFrequencyOnlyForwardTransform (d.data());
        for (int i = 0; i < 1024; ++i)
            spec[i] = juce::jmax (juce::Decibels::gainToDecibels (d[(size_t) i] / 512.0f), spec[i] - 3.0f);
        mIn  = juce::jmax (p.inPeak.load(),  mIn * 0.85f);
        mOut = juce::jmax (p.outPeak.load(), mOut * 0.85f);
        mode.setButtonText (p.v ("mode") > 0.5f ? "SATURATION" : "DISTORT");
        if (waiting && p.recording.load())
            scan.setButtonText ("DINLIYOR %" + juce::String (100 * p.pos.load() / (int) p.capture.size()));
        else if (waiting)
        {
            waiting = false;
            res = analyse (p.capture, p.sr);
            typeA.setEnabled (res.ok); typeB.setEnabled (res.ok);
            scan.setButtonText (res.ok ? "HAZIR - TYPE SEC" : "SES YOK - TEKRAR");
        }
        repaint();
    }

public:
    explicit Editor (VokalEQ& proc) : AudioProcessorEditor (proc), p (proc)
    {
        setLookAndFeel (&look);
        for (auto& s : k)
        {
            s.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            s.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 90, 20);
            addAndMakeVisible (s);
        }
        auto style = [this] (juce::TextButton& b)
        {
            b.setColour (juce::TextButton::buttonColourId, panel);
            b.setColour (juce::TextButton::buttonOnColourId, pink);
            addAndMakeVisible (b);
        };
        for (auto* b : { &scan, &typeA, &typeB, &mode }) style (*b);
        const char* names[] = { "LOW CUT", "LOW SHELF", "BELL 1", "BELL 2", "BELL 3", "HIGH SHELF", "HIGH CUT" };
        for (int i = 0; i < NB; ++i)
        {
            style (sel[i]); sel[i].setButtonText (names[i]);
            sel[i].onClick = [this, i] { select (i); };
            sel[i].setBounds (14 + i * 128, 454, 122, 28);
        }
        attach (3, "air"); attach (4, "dist"); attach (5, "out");
        select (2);
        typeA.setEnabled (false); typeB.setEnabled (false);
        typeA.onClick = [this] { apply (false); };
        typeB.onClick = [this] { apply (true); };
        mode.onClick = [this] { set ("mode", p.v ("mode") > 0.5f ? 0.0f : 1.0f); };
        scan.onClick = [this]
        {
            if (p.recording.load() || p.capture.empty()) return;
            p.pos = 0; p.recording = true; waiting = true;
            typeA.setEnabled (false); typeB.setEnabled (false);
        };
        scan.setBounds (680, 70, 214, 48);
        typeA.setBounds (736, 124, 79, 28); typeB.setBounds (815, 124, 79, 28);
        const int kx[] = { 20, 130, 240, 420, 640, 850 };
        for (int i = 0; i < 6; ++i) k[i].setBounds (kx[i], 512, 100, 100);
        mode.setBounds (745, 548, 95, 28);
        setSize (980, 630);
        startTimerHz (30);
    }
    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (bg);
        g.setColour (pink); g.setFont (24.0f);
        g.drawText ("EQ METREAL", 16, 10, 300, 36, juce::Justification::left);
        g.setColour (panel);
        g.fillRoundedRectangle (370, 490, 200, 132, 8); g.fillRoundedRectangle (590, 490, 260, 132, 8);
        g.setColour (juce::Colours::white); g.setFont (14.0f);
        const char* t[] = { "FREQ", "GAIN", "Q", "AIR", "DISTORTION", "OUT" };
        for (int i = 0; i < 6; ++i) g.drawText (t[i], k[i].getX(), 494, 100, 18, juce::Justification::centred);

        g.setFont (11.0f);
        for (float f : { 20.f, 50.f, 100.f, 200.f, 500.f, 1000.f, 2000.f, 5000.f, 10000.f, 20000.f })
        {
            g.setColour (juce::Colours::white.withAlpha (0.1f)); g.drawVerticalLine ((int) fx (f), gr.getY(), gr.getBottom());
            g.setColour (juce::Colours::grey);
            g.drawText (f < 1000 ? juce::String ((int) f) : juce::String ((int) f / 1000) + "k",
                        (int) fx (f) - 20, (int) gr.getBottom() - 14, 40, 12, juce::Justification::centred);
        }
        for (int db = -18; db <= 18; db += 6)
        {
            g.setColour (juce::Colours::white.withAlpha (db == 0 ? 0.35f : 0.08f));
            g.drawHorizontalLine ((int) dy ((float) db), gr.getX(), gr.getRight());
        }

        g.saveState();
        g.reduceClipRegion (gr.toNearestInt());
        Coef c[NB];
        for (int b = 0; b < NB; ++b)
            c[b] = design (b, p.sr, p.v (bid (b, "f")), p.v (bid (b, "g")), p.v (bid (b, "q")));
        juce::Path curve, sp;
        for (float x = gr.getX(); x <= gr.getRight(); x += 2)
        {
            const float f = xf (x);
            double m = 1;
            for (auto& co : c) m *= co.getMagnitudeForFrequency (f, p.sr);
            const float y = dy ((float) juce::Decibels::gainToDecibels (m));
            const float db = spec[juce::jlimit (0, 1023, (int) (f * 2048 / p.sr))];
            const float sy = juce::jmap (juce::jlimit (-90.0f, 0.0f, db), -90.0f, 0.0f, gr.getBottom(), gr.getY() + 60);
            if (x == gr.getX()) { curve.startNewSubPath (x, y); sp.startNewSubPath (x, sy); }
            else { curve.lineTo (x, y); sp.lineTo (x, sy); }
        }
        g.setColour (pink.withAlpha (0.45f)); g.strokePath (sp, juce::PathStrokeType (1.3f));
        g.setColour (pink); g.strokePath (curve, juce::PathStrokeType (3.0f));
        for (int b = 0; b < NB; ++b)
        {
            auto n = node (b);
            g.setColour (b == band ? juce::Colours::white : pink);
            g.fillEllipse (n.x - 7, n.y - 7, 14, 14);
        }
        auto meter = [&] (float level) { return juce::jlimit (0.0f, 1.0f, (juce::Decibels::gainToDecibels (level) + 60) / 60); };
        g.restoreState();
        float x = 926;
        for (float lv : { meter (mIn), meter (mOut) })
        {
            g.setColour (panel); g.fillRect (x, 58.0f, 14.0f, 390.0f);
            g.setColour (pink);  g.fillRect (x, 448 - 390 * lv, 14.0f, 390 * lv);
            x += 24;
        }
        g.setColour (juce::Colours::white);
        g.drawText ("IN  OUT", 920, 454, 56, 16, juce::Justification::centred);
    }
    void mouseDown (const juce::MouseEvent& e) override
    {
        drag = -1;
        for (int b = 0; b < NB; ++b)
            if (node (b).getDistanceFrom (e.position) < 12) drag = b;
        if (drag >= 0) select (drag);
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (drag < 0) return;
        set (bid (drag, "f"), xf (e.position.x));
        if (drag != 0 && drag != 6)
            set (bid (drag, "g"), juce::jlimit (-18.0f, 18.0f, (gr.getCentreY() - e.position.y) / (gr.getHeight() * 0.5f) * 24));
    }
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails& w) override
    {
        set (bid (band, "q"), juce::jlimit (0.3f, 8.0f, p.v (bid (band, "q")) * (1 + w.deltaY)));
    }
};

juce::AudioProcessorEditor* VokalEQ::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new VokalEQ(); }

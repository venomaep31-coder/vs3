// VokalEQ v2 DSP cekirdegi (saf C++17, JUCE bagimsiz)
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
namespace vdsp {
constexpr float PI = 3.14159265f;
inline float db2lin (float d) { return std::pow (10.f, d / 20.f); }
inline float lin2db (float x) { return 20.f * std::log10 (x + 1e-9f); }
enum Type { Bell, LowShelf, HighShelf, HighPass, LowPass, Notch, BandPass };
enum Chan { Stereo, Mid, Side };

struct SVF {   // TPT filtre: hizli modulasyonda kararli, bellek ayirmaz
    float a1 = 0, a2 = 0, a3 = 0, m0 = 1, m1 = 0, m2 = 0, z1 = 0, z2 = 0;
    void set (Type t, float sr, float f, float q, float gainDb) {
        float A = std::pow (10.f, gainDb / 40.f), g = std::tan (PI * std::min (f, sr * .45f) / sr), k = 1 / q;
        switch (t) {
            case Bell:      k /= A; m0 = 1; m1 = k * (A*A - 1); m2 = 0; break;
            case LowShelf:  g /= std::sqrt (A); m0 = 1; m1 = k * (A - 1); m2 = A*A - 1; break;
            case HighShelf: g *= std::sqrt (A); m0 = A*A; m1 = k * (1 - A) * A; m2 = 1 - A*A; break;
            case HighPass:  m0 = 1; m1 = -k; m2 = -1; break;
            case LowPass:   m0 = 0; m1 = 0;  m2 = 1;  break;
            case Notch:     m0 = 1; m1 = -k; m2 = 0;  break;
            case BandPass:  m0 = 0; m1 = k;  m2 = 0;  break;
        }
        a1 = 1 / (1 + g * (g + k)); a2 = g * a1; a3 = g * a2;
    }
    float run (float x) {
        float v3 = x - z2, v1 = a1*z1 + a2*v3, v2 = z2 + a2*z1 + a3*v3;
        z1 = 2*v1 - z1; z2 = 2*v2 - z2;
        return m0*x + m1*v1 + m2*v2;
    }
};

struct BandParams {
    bool on = true, dyn = false, boost = false;   // boost: esik asilinca ac
    Type type = Bell; Chan chan = Stereo;
    float freq = 1000, gain = 0, q = .71f, thr = -24, ratio = 3;
};

struct DynBand {
    BandParams p; SVF f[2], det[2]; float env = 0, sr = 48000; int tick = 0;
    void prepare (float rate) { sr = rate; env = 0; tick = 0; for (int c = 0; c < 2; ++c) f[c] = det[c] = SVF(); }
    // a = Mid, b = Side (Stereo modunda ikisi de islenir; lineer oldugu icin L/R ile esdeger)
    void run (float& a, float& b) {
        if (! p.on) return;
        const bool useA = p.chan != Side, useB = p.chan != Mid;
        float level = 0;
        if (p.dyn) {
            Type d = p.type == LowShelf ? LowPass : p.type == HighShelf ? HighPass : BandPass;
            if (tick == 0) for (auto& s : det) s.set (d, sr, p.freq, p.q, 0);
            if (useA) level = std::abs (det[0].run (a));
            if (useB) level = std::max (level, std::abs (det[1].run (b)));
            float t = level > env ? .005f : .08f;   // attack / release (sn)
            env += (1 - std::exp (-1 / (t * sr))) * (level - env);
        }
        if (tick == 0) {
            float g = p.gain;
            if (p.dyn) {
                float amt = std::min (18.f, std::max (0.f, lin2db (env) - p.thr) * (1 - 1 / p.ratio));
                g += p.boost ? amt : -amt;
            }
            for (auto& s : f) s.set (p.type, sr, p.freq, p.q, g);
        }
        tick = (tick + 1) & 15;
        if (useA) a = f[0].run (a);
        if (useB) b = f[1].run (b);
    }
};

enum Mode { Tape, Tube, SoftClip, Fuzz };
struct ColorParams { Mode mode = Tape; float midAir = 0, highAir = 0, drive = 0, tone = 1, mix = 1; };  // 0..1

struct Color {   // kanal basina bir tane; 4x oversample edilmis hizda calistir
    SVF mid, high, lp; float env = 0, dcx = 0, dcy = 0, sr = 192000;
    ColorParams p;
    void prepare (float rate) { sr = rate; mid = high = lp = SVF(); env = dcx = dcy = 0; update (p); }
    void update (const ColorParams& n) {
        p = n;
        mid.set (HighPass, sr, 3500, .7f, 0); high.set (HighPass, sr, 10000, .7f, 0);
        lp.set (LowPass, sr, 1500 * std::pow (13.f, p.tone), .7f, 0);
    }
    float shape (float x) const {
        const float k = 1 + p.drive * (p.mode == Fuzz ? 30.f : 8.f), v = k * x, norm = std::pow (k, -.6f);
        switch (p.mode) {
            case Tape:     return std::tanh (v) * norm;
            case Tube:     return (std::tanh (v + .3f) - std::tanh (.3f)) * norm;   // cift harmonikler
            case SoftClip: { float c = std::clamp (v, -1.5f, 1.5f); return (c - c*c*c / 6.75f) * norm; }
            default:       return std::clamp (v, -.5f, .7f) * norm;
        }
    }
    float air (float x) {
        float m = mid.run (x), h = high.run (x);
        // parlak anlarda (S/S) exciter'i kis: sertlik onleme
        env += (std::abs (m) > env ? .002f : .0002f) * (std::abs (m) - env);
        float soft = 1 / (1 + 8 * env);
        return x + p.midAir  * soft * (.6f * m + .25f * std::tanh (3 * m))
                 + p.highAir * soft * (1.3f * h + .35f * std::tanh (4 * h));
    }
    float run (float x) {
        x = air (x);
        float wet = x + std::min (1.f, p.drive * 5) * (lp.run (shape (x)) - x);
        x += p.mix * (wet - x);
        dcy = x - dcx + (1 - 30 / sr) * dcy; dcx = x;   // DC engelleyici
        return dcy;
    }
};

struct Profile { const char* name; std::array<BandParams, 8> band; ColorParams color; };

// x: 4-8 sn mono vokal. Ses thread'inde CAGIRMA.
inline std::vector<Profile> analyse (const std::vector<float>& x, float sr) {
    auto level = [&] (float f, float q) {   // bandin yuksek (%85) seviyesi, dB
        SVF s; s.set (BandPass, sr, f, q, 0);
        std::vector<float> r; const size_t hop = (size_t) (sr * .02f);
        double e = 0, all = 0; size_t n = 0;
        for (float v : x) {
            float y = s.run (v); e += y*y; all += v*v;
            if (++n == hop) { if (all / hop > 1e-4) r.push_back ((float) (10 * std::log10 (e / hop + 1e-12))); e = all = 0; n = 0; }
        }
        if (r.size() < 25) return -200.f;           // yeterli ses yok
        std::nth_element (r.begin(), r.begin() + r.size() * 85 / 100, r.end());
        return r[r.size() * 85 / 100];
    };
    const float ref = level (1000, .7f);
    if (ref < -100) return {};
    auto peak = [&] (float lo, float hi, float& excess) {   // komsularindan en cok firlayan frekans
        float best = lo; excess = 0;
        for (float f = lo; f < hi; f *= 1.12f) {
            float d = level (f, 6) - .5f * (level (f / 1.4f, 6) + level (f * 1.4f, 6));
            if (d > excess) { excess = d; best = f; }
        }
        return best;
    };
    float mudX, resX, sibX;
    const float mudF = peak (200, 400, mudX), resF = peak (500, 4000, resX), sibF = peak (5000, 9000, sibX);
    const float mud    = std::clamp ((level (300, 1.4f) - ref) * .4f, 0.f, 5.f);
    const float dull   = std::clamp ((ref - 20 - level (11000, .9f)) * .3f, 0.f, 4.f);
    const float sibThr = level (sibF, 3) - 4, resThr = level (resF, 6) - 3;

    auto make = [&] (const char* name, float body, float pres, float shelf, ColorParams c) {
        auto B = [] (Type t, float f, float g, float q) { BandParams b; b.type = t; b.freq = f; b.gain = g; b.q = q; return b; };
        Profile p { name, {{ B (HighPass, 80, 0, .71f), B (LowShelf, 160, body, .71f), B (Bell, mudF, -mud, 1.2f),
            B (Bell, resF, 0, 6), B (Bell, sibF, 0, 3), B (Bell, 3500, pres, .9f),
            B (HighShelf, 10000, shelf, .71f), B (LowPass, 20000, 0, .71f) }}, c };
        for (int i : { 3, 4 }) p.band[i].dyn = true;
        p.band[3].thr = resThr; p.band[3].ratio = resX > 4 ? 4.f : 2.f;
        p.band[4].thr = sibThr; p.band[4].ratio = 4;
        p.band[7].on = false;
        return p;
    };
    return { make ("Clean & Balanced",     0,    1,    dull * .5f, { Tape, .10f, .10f, .05f, 1,   1 }),
             make ("Bright & Airy",      -2,    2,    dull,       { Tape, .40f, .50f, .10f, 1,   1 }),
             make ("Warm & Driven",       2,    1,    dull * .3f, { Tube, .10f, .10f, .45f, .7f, .7f }) };
}
}

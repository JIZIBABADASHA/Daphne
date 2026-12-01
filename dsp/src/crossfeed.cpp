#include "daphne/dsp/crossfeed.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace daphne::dsp {

void Crossfeed::set_params(bool enabled, double amount, double fc, bool bs2b) {
    auto p = std::make_unique<Params>();
    p->enabled = enabled;
    p->amount = std::isnan(amount) ? 0.0 : std::clamp(amount, 0.0, 1.0);
    p->fc = std::isnan(fc) ? 700.0 : std::clamp(fc, 100.0, 3000.0);
    p->bs2b = bs2b;
    want_on_.store(enabled, std::memory_order_relaxed);
    box_.post(std::move(p));
}

void Crossfeed::prepare(const Format& in) {
    fmt_ = in;
    reset();
}

void Crossfeed::reset() {
    // a reset (seek, new track) jumps straight to the newest parameters
    if (const Params* p = box_.take()) retarget(*p, true);
    else if (const Params* c = box_.current()) retarget(*c, true);
    else retarget(Params{}, true);
    lp_l_ = lp_r_ = lph_l_ = lph_r_ = 0.0;
}

Crossfeed::Coef Crossfeed::coef(const Params& p) const {
    constexpr double kTwoPi = 6.283185307179586;
    const double rate = static_cast<double>(std::max(1, fmt_.rate)), dt = 1.0 / rate;
    // off keeps the coefficients where they are: only k, g and d move (to 0, 1, 0)
    if (!p.enabled) return {0.0, 1.0, 0.0, target_.a, target_.ah};
    const double k = p.amount;
    if (p.bs2b && k > 0.0 && k < 1.0) {
        const double feed = 20.0 * std::log10((1.0 - k) / k);
        const double gbLo = feed * -5.0 / 6.0 - 3.0, gbHi = feed / 6.0 - 3.0;
        const double gLo = std::pow(10.0, gbLo / 20.0), gHi = 1.0 - std::pow(10.0, gbHi / 20.0);
        if (gHi > 1e-9) {
            const double fcHi = std::min(p.fc * std::pow(2.0, (gbLo - 20.0 * std::log10(gHi)) / 12.0), 0.45 * rate);
            const double g = 1.0 / (1.0 - gHi + gLo);
            return {g * gLo, g, g * gHi, 1.0 - std::exp(-kTwoPi * p.fc / rate), 1.0 - std::exp(-kTwoPi * fcHi / rate)};
        }
        return {k, 1.0 - k, 0.0, 1.0 - std::exp(-kTwoPi * p.fc / rate), target_.ah};
    }
    return {k, 1.0 - k, 0.0, dt / (1.0 / (p.fc * kTwoPi) + dt), target_.ah};
}

void Crossfeed::retarget(const Params& p, bool jump) {
    const Coef t = coef(p);
    target_ = t;
    const bool off = c_.k == 0.0 && c_.d == 0.0 && c_.g == 1.0 && ramp_left_ == 0;
    if (jump || off) c_.a = t.a, c_.ah = t.ah;   // while off nothing depends on the low-passes
    if (jump) {
        c_ = t;
        ramp_left_ = 0;
        return;
    }
    if (c_.k == t.k && c_.g == t.g && c_.d == t.d && c_.a == t.a && c_.ah == t.ah) {
        ramp_left_ = 0;
        return;
    }
    ramp_left_ = std::max(1, static_cast<int>(std::lround(ramp_ms_ * 1e-3 * fmt_.rate)));
    const double n = ramp_left_;
    step_ = {(t.k - c_.k) / n, (t.g - c_.g) / n, (t.d - c_.d) / n, (t.a - c_.a) / n, (t.ah - c_.ah) / n};
}

bool Crossfeed::is_identity() const {
    return fmt_.channels != 2 ||
           (!want_on_.load(std::memory_order_relaxed) && c_.k == 0.0 && c_.d == 0.0 && c_.g == 1.0 && ramp_left_ == 0);
}

int Crossfeed::process(const double* in, int frames, double* out) {
    const int ch = fmt_.channels;
    if (ch == 2)
        if (const Params* p = box_.take()) retarget(*p, false);
    const auto idle = [&] { return c_.k == 0.0 && c_.d == 0.0 && c_.g == 1.0 && ramp_left_ == 0; };
    if (ch != 2 || idle()) {
        if (in != out) std::copy(in, in + static_cast<size_t>(frames) * ch, out);
        if (ch == 2) lp_l_ = lp_r_ = lph_l_ = lph_r_ = 0.0;   // off: the low-passes start from rest when switched on again
        return frames;
    }
    double l = lp_l_, r = lp_r_, hl = lph_l_, hr = lph_r_;
    int i = 0;
    for (; i < frames && ramp_left_ > 0; ++i) {   // ramping: every coefficient moves each frame and ends exactly on its target
        if (--ramp_left_ == 0) c_ = target_;
        else c_.k += step_.k, c_.g += step_.g, c_.d += step_.d, c_.a += step_.a, c_.ah += step_.ah;
        const double xl = in[2 * i], xr = in[2 * i + 1];
        l = (xl - l) * c_.a + l;
        r = (xr - r) * c_.a + r;
        hl = (xl - hl) * c_.ah + hl;
        hr = (xr - hr) * c_.ah + hr;
        out[2 * i] = r * c_.k + c_.g * xl - c_.d * hl;
        out[2 * i + 1] = l * c_.k + c_.g * xr - c_.d * hr;
    }
    if (idle()) {   // the ramp to off ended inside this block: the rest passes through
        std::copy(in + 2 * static_cast<size_t>(i), in + 2 * static_cast<size_t>(frames), out + 2 * static_cast<size_t>(i));
        lp_l_ = lp_r_ = lph_l_ = lph_r_ = 0.0;
        return frames;
    }
    const double k = c_.k, a = c_.a, g = c_.g, d = c_.d, ah = c_.ah;
    if (d == 0.0) {   // the mix: no shelf (the same arithmetic as before it existed)
        for (; i < frames; ++i) {
            const double xl = in[2 * i], xr = in[2 * i + 1];
            l = (xl - l) * a + l;
            r = (xr - r) * a + r;
            out[2 * i] = r * k + g * xl;
            out[2 * i + 1] = l * k + g * xr;
        }
    } else {
        for (; i < frames; ++i) {
            const double xl = in[2 * i], xr = in[2 * i + 1];
            l = (xl - l) * a + l;
            r = (xr - r) * a + r;
            hl = (xl - hl) * ah + hl;
            hr = (xr - hr) * ah + hr;
            out[2 * i] = r * k + g * xl - d * hl;
            out[2 * i + 1] = l * k + g * xr - d * hr;
        }
    }
    lp_l_ = l;
    lp_r_ = r;
    lph_l_ = hl;
    lph_r_ = hr;
    return frames;
}

}  // namespace daphne::dsp

#include "daphne/dsp/match.h"

#include <algorithm>
#include <cmath>

namespace daphne::dsp {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kMax = 15.848931924611133;   // ±24 dB
}  // namespace

void KMeter::prepare(int rate, int channels) {
    ch_ = channels;
    z_.assign(static_cast<size_t>(channels) * 4, 0.0);
    a_ = 1.0 - std::exp(-1.0 / (3.0 * rate));
    // BS.1770's two stages from their analog prototypes (RBJ forms at the stated f0 / gain / Q)
    {
        const double A = std::pow(10.0, 3.999843853973347 / 40.0), w = 2 * kPi * std::min(1681.974450955533, 0.49 * rate) / rate;
        const double c = std::cos(w), s = std::sin(w), alpha = s / (2 * 0.7071752369554196), sq = 2 * std::sqrt(A) * alpha;
        const double a0 = (A + 1) - (A - 1) * c + sq;
        shelf_ = {A * ((A + 1) + (A - 1) * c + sq) / a0, -2 * A * ((A - 1) + (A + 1) * c) / a0, A * ((A + 1) + (A - 1) * c - sq) / a0,
                  2 * ((A - 1) - (A + 1) * c) / a0, ((A + 1) - (A - 1) * c - sq) / a0};
    }
    {
        const double w = 2 * kPi * 38.13547087602444 / rate, c = std::cos(w), alpha = std::sin(w) / (2 * 0.5003270373238773), a0 = 1 + alpha;
        hp_ = {(1 + c) / 2 / a0, -(1 + c) / a0, (1 + c) / 2 / a0, -2 * c / a0, (1 - alpha) / a0};
    }
}

void KMeter::reset() { std::fill(z_.begin(), z_.end(), 0.0); }

void KMeter::add(const double* x, int frames, double& e) {
    const Bq s = shelf_, h = hp_;
    const double a = a_;
    for (int f = 0; f < frames; ++f) {
        double sum = 0.0;
        for (int c = 0; c < ch_; ++c) {
            double* z = &z_[static_cast<size_t>(c) * 4];
            double v = x[static_cast<size_t>(f) * ch_ + c];
            double y = s.b0 * v + z[0];
            z[0] = s.b1 * v - s.a1 * y + z[1];
            z[1] = s.b2 * v - s.a2 * y;
            v = y;
            y = h.b0 * v + z[2];
            z[2] = h.b1 * v - h.a1 * y + z[3];
            z[3] = h.b2 * v - h.a2 * y;
            sum += y * y;
        }
        e += a * (sum - e);
    }
}

void MatchIn::prepare(const Format& in) {
    fmt_ = in;
    k_.prepare(in.rate, in.channels);
}

int MatchIn::process(const double* in, int frames, double* out) {
    if (s_->measure.load(std::memory_order_relaxed) && !s_->compare.load(std::memory_order_relaxed)) k_.add(in, frames, s_->ein);
    if (in != out) std::copy(in, in + static_cast<size_t>(frames) * fmt_.channels, out);
    return frames;
}

void MatchOut::prepare(const Format& in) {
    fmt_ = in;
    k_.prepare(in.rate, in.channels);
    ramp_ = 1.0 - std::exp(-1.0 / (0.025 * in.rate));
}

bool MatchOut::is_identity() const { return !s_->compare.load(std::memory_order_relaxed) && gain_ == 1.0; }

int MatchOut::process(const double* in, int frames, double* out) {
    const bool compare = s_->compare.load(std::memory_order_relaxed);
    if (!compare && s_->measure.load(std::memory_order_relaxed)) k_.add(in, frames, s_->eout);
    if (compare && s_->ein > 1e-10) to_ = std::clamp(std::sqrt(s_->eout / s_->ein), 1 / kMax, kMax);
    const double to = compare ? to_ : 1.0;
    const int ch = fmt_.channels;
    const size_t n = static_cast<size_t>(frames) * ch;
    if (gain_ == to && to == 1.0) {
        if (in != out) std::copy(in, in + n, out);
        return frames;
    }
    for (int f = 0; f < frames; ++f) {
        if (gain_ != to) {
            gain_ += (to - gain_) * ramp_;
            if (std::abs(gain_ - to) < 1e-7) gain_ = to;
        }
        for (int c = 0; c < ch; ++c) out[static_cast<size_t>(f) * ch + c] = in[static_cast<size_t>(f) * ch + c] * gain_;
    }
    return frames;
}

}  // namespace daphne::dsp

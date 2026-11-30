#include "daphne/dsp/channel.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace daphne::dsp {

namespace {
double clean(double v, double lo, double hi, double dflt) { return std::isnan(v) ? dflt : std::clamp(v, lo, hi); }
bool is_unit(const double m[4]) { return m[0] == 1.0 && m[1] == 0.0 && m[2] == 0.0 && m[3] == 1.0; }
}  // namespace

void Channel::matrix(const ChannelParams& p, double m[4]) {
    const double w = p.mono ? 0.0 : clean(p.width, 0.0, 2.0, 1.0);
    // width: L' = (1+w)/2 L + (1-w)/2 R, R' = (1-w)/2 L + (1+w)/2 R (w = 1: the identity)
    double a = (1.0 + w) * 0.5, b = (1.0 - w) * 0.5;
    double r0[2] = {a, b}, r1[2] = {b, a};   // rows for L' and R'
    if (p.swap) std::swap(r0, r1);
    const double bal = clean(p.balance, -1.0, 1.0, 0.0);
    const double gl = bal > 0 ? 1.0 - bal : 1.0, gr = bal < 0 ? 1.0 + bal : 1.0;
    const double sign = p.invert ? -1.0 : 1.0;
    m[0] = r0[0] * gl * sign, m[1] = r0[1] * gl * sign;
    m[2] = r1[0] * gr * sign, m[3] = r1[1] * gr * sign;
}

void Channel::set_params(const ChannelParams& p) {
    auto q = std::make_unique<ChannelParams>(p);
    q->width = clean(p.width, 0.0, 2.0, 1.0);
    q->balance = clean(p.balance, -1.0, 1.0, 0.0);
    q->delay_l_ms = clean(p.delay_l_ms, 0.0, kMaxDelayMs, 0.0);
    q->delay_r_ms = clean(p.delay_r_ms, 0.0, kMaxDelayMs, 0.0);
    double m[4];
    matrix(*q, m);
    want_identity_.store(is_unit(m) && !q->limiter && q->delay_l_ms == 0.0 && q->delay_r_ms == 0.0, std::memory_order_relaxed);
    box_.post(std::move(q));
}

void Channel::prepare(const Format& in) {
    fmt_ = in;
    const size_t n = static_cast<size_t>(std::ceil(kMaxDelayMs * 1e-3 * std::max(1, in.rate))) + 1;
    dl_.assign(n, 0.0);
    dr_.assign(n, 0.0);
    rel_ = 1.0 - std::exp(-1.0 / (0.06 * std::max(1, in.rate)));
    reset();
}

void Channel::reset() {
    std::fill(dl_.begin(), dl_.end(), 0.0);
    std::fill(dr_.begin(), dr_.end(), 0.0);
    wl_ = wr_ = 0;
    lim_ = 1.0;
    if (const ChannelParams* p = box_.take()) retarget(*p, true);
    else if (const ChannelParams* c = box_.current()) retarget(*c, true);
    else retarget(ChannelParams{}, true);
}

void Channel::retarget(const ChannelParams& p, bool jump) {
    double t[4];
    matrix(p, t);
    std::copy(t, t + 4, target_);
    limiter_ = p.limiter;
    if (!limiter_) lim_ = 1.0;
    const int cap = static_cast<int>(dl_.size()) - 1;
    nl_ = std::clamp(static_cast<int>(std::lround(p.delay_l_ms * 1e-3 * fmt_.rate)), 0, std::max(0, cap));
    nr_ = std::clamp(static_cast<int>(std::lround(p.delay_r_ms * 1e-3 * fmt_.rate)), 0, std::max(0, cap));
    if (jump || std::equal(m_, m_ + 4, t)) {
        std::copy(t, t + 4, m_);
        ramp_left_ = 0;
        return;
    }
    ramp_left_ = std::max(1, static_cast<int>(std::lround(ramp_ms_ * 1e-3 * fmt_.rate)));
    for (int k = 0; k < 4; ++k) step_[k] = (t[k] - m_[k]) / ramp_left_;
}

bool Channel::is_identity() const {
    return fmt_.channels != 2 || (want_identity_.load(std::memory_order_relaxed) && is_unit(m_) && ramp_left_ == 0 && nl_ == 0 && nr_ == 0 && !limiter_);
}

int Channel::process(const double* in, int frames, double* out) {
    const int ch = fmt_.channels;
    if (ch == 2)
        if (const ChannelParams* p = box_.take()) retarget(*p, false);
    if (ch != 2 || (is_unit(m_) && ramp_left_ == 0 && nl_ == 0 && nr_ == 0 && !limiter_)) {
        if (in != out) std::copy(in, in + static_cast<size_t>(frames) * ch, out);
        return frames;
    }
    const int size = static_cast<int>(dl_.size());
    for (int i = 0; i < frames; ++i) {
        if (ramp_left_ > 0) {
            if (--ramp_left_ == 0) std::copy(target_, target_ + 4, m_);
            else for (int k = 0; k < 4; ++k) m_[k] += step_[k];
        }
        const double xl = in[2 * i], xr = in[2 * i + 1];
        double l = m_[0] * xl + m_[1] * xr, r = m_[2] * xl + m_[3] * xr;
        // delay: write now, read nl_ frames back (0: the sample itself)
        dl_[static_cast<size_t>(wl_)] = l;
        l = dl_[static_cast<size_t>((wl_ - nl_ + size) % size)];
        if (++wl_ == size) wl_ = 0;
        dr_[static_cast<size_t>(wr_)] = r;
        r = dr_[static_cast<size_t>((wr_ - nr_ + size) % size)];
        if (++wr_ == size) wr_ = 0;
        if (limiter_) {
            // back up towards 1, but never past what keeps this sample at the ceiling
            if (lim_ < 1.0) {
                lim_ += (1.0 - lim_) * rel_;
                if (lim_ > 0.999999) lim_ = 1.0;
            }
            const double pk = std::max(std::abs(l), std::abs(r));
            if (pk * lim_ > kCeiling) lim_ = kCeiling / pk;
            l *= lim_;
            r *= lim_;
        }
        out[2 * i] = l;
        out[2 * i + 1] = r;
    }
    return frames;
}

}  // namespace daphne::dsp

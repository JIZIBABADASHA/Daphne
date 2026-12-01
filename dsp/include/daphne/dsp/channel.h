#pragma once
// Stereo channel tools after the EQ: mono / stereo width, left-right swap, balance, polarity, a delay
// per channel (speakers at different distances) and a peak limiter. Stereo only (any other channel
// count passes through).
//
// The first five are one 2x2 matrix
//
//   L' = m00 L + m01 R,  R' = m10 L + m11 R
//
// built as width (mid / side: m = (L+R)/2, s = (L-R)/2 x width; mono is width 0), then swap, then the
// balance (the far side turned down) and the polarity. A change ramps the four values linearly over
// ramp_ms, whatever the block size, so a switch never steps the output; the identity matrix with no
// delay and the limiter off copies the input (bit-exact).
//
// The delay lines retain recent audio even with the delay set to zero. A live delay change
// crossfades between read positions once the requested history is available.
// The limiter keeps every sample at or below its ceiling (-1 dBFS): the gain drops at once to
// ceiling / peak and comes back with a one-pole release (~60 ms). Both channels share one gain.
//
// set_params() may be called from any (one) control thread at any time; it never blocks the audio
// thread (mailbox.h).

#include <atomic>
#include <vector>

#include "daphne/dsp/block.h"
#include "daphne/dsp/mailbox.h"

namespace daphne::dsp {

struct ChannelParams {
    double width = 1.0;      // 0 (mono) .. 2
    bool mono = false;       // the same as width 0
    bool swap = false;
    double balance = 0.0;    // -1 (left only) .. 1 (right only)
    bool invert = false;
    double delay_l_ms = 0.0, delay_r_ms = 0.0;   // 0 .. kMaxDelayMs
    bool limiter = false;
    // the whole matrix scaled (0 .. 1): the room the automatic preamp leaves a width above 1, whose largest gain is
    // the width itself (a signal opposite in the two channels); 1 at width 1 or below keeps the identity
    double gain = 1.0;
};

class Channel final : public Block {
public:
    static constexpr double kMaxDelayMs = 20.0;
    static constexpr double kCeiling = 0.8912509381337456;   // -1 dBFS

    explicit Channel(double ramp_ms = 20.0) : ramp_ms_(ramp_ms) {}

    void set_params(const ChannelParams& p);

    void prepare(const Format& in) override;
    Format output_format() const override { return fmt_; }
    int process(const double* in, int frames, double* out) override;
    int latency_frames() const override { return 0; }
    void reset() override;
    bool is_identity() const override;

    // the matrix for these parameters: m00 m01 m10 m11
    static void matrix(const ChannelParams& p, double m[4]);

private:
    void retarget(const ChannelParams& p, bool jump);

    Format fmt_{};
    Mailbox<ChannelParams> box_;
    std::atomic<bool> want_identity_{true};   // the newest posted parameters (for is_identity)
    double ramp_ms_;
    // audio thread only
    double m_[4] = {1, 0, 0, 1}, target_[4] = {1, 0, 0, 1}, step_[4] = {0, 0, 0, 0};
    int ramp_frames_ = 1, ramp_left_ = 0;
    bool limiter_ = false;
    double lim_ = 1.0, rel_ = 0.0;
    std::vector<double> dl_, dr_;   // delay lines, kMaxDelayMs + 1 frame each
    int nl_ = 0, nr_ = 0, next_l_ = 0, next_r_ = 0, want_l_ = 0, want_r_ = 0;
    int delay_left_ = 0, write_ = 0, history_ = 0;
};

}  // namespace daphne::dsp

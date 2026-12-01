#pragma once
// Loudness match for the host's "hold to hear the original" (A/B): MatchIn, right after the volume, follows the
// K-weighted (ITU-R BS.1770) energy of what goes into the processing; MatchOut, after it, follows what comes out and,
// when comparing, plays its input (the processing is off then) at the ratio of the two, so the original is heard
// at the processed sound's loudness. Both follow with a ~3 s time constant and only while measuring (the processing on,
// not comparing); the ratio is held while comparing, limited to ±24 dB and ramped (~25 ms).
//
// set_mode() may be called from any thread (atomics); everything else runs on the audio thread. The two blocks share
// a MatchState owned by the chain. Neither has latency; MatchIn never changes samples.

#include <atomic>
#include <memory>
#include <vector>

#include "daphne/dsp/block.h"

namespace daphne::dsp {

struct MatchState {
    std::atomic<bool> measure{false}, compare{false};
    double ein = 0.0, eout = 0.0;   // audio thread only
    void set_mode(bool m, bool c) {
        measure.store(m, std::memory_order_relaxed);
        compare.store(c, std::memory_order_relaxed);
    }
};

// K-weighting (two biquads per channel) and the energy follower
class KMeter {
public:
    void prepare(int rate, int channels);
    void reset();
    // adds frames of interleaved samples to the follower e
    void add(const double* x, int frames, double& e);

private:
    struct Bq { double b0, b1, b2, a1, a2; };
    Bq shelf_{}, hp_{};
    std::vector<double> z_;   // 4 states per channel
    int ch_ = 0;
    double a_ = 0.0;
};

class MatchIn final : public Block {
public:
    explicit MatchIn(std::shared_ptr<MatchState> s) : s_(std::move(s)) {}
    void prepare(const Format& in) override;
    Format output_format() const override { return fmt_; }
    int process(const double* in, int frames, double* out) override;
    int latency_frames() const override { return 0; }
    void reset() override { k_.reset(); }
    bool is_identity() const override { return true; }

private:
    std::shared_ptr<MatchState> s_;
    Format fmt_{};
    KMeter k_;
};

class MatchOut final : public Block {
public:
    explicit MatchOut(std::shared_ptr<MatchState> s) : s_(std::move(s)) {}
    void prepare(const Format& in) override;
    Format output_format() const override { return fmt_; }
    int process(const double* in, int frames, double* out) override;
    int latency_frames() const override { return 0; }
    void reset() override { k_.reset(); }
    bool is_identity() const override;

private:
    std::shared_ptr<MatchState> s_;
    Format fmt_{};
    KMeter k_;
    double gain_ = 1.0, to_ = 1.0, ramp_ = 0.0;
};

}  // namespace daphne::dsp

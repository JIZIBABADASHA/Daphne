#pragma once
// A processing stage in a shared library, for a host that adds its own stage to the chain (MIKU's DSP
// extensions: MIKU Pro DSP / De-Asspy). The library has the "prodsp" C ABI, version 1:
//
//   int    prodsp_abi(void)                                       1
//   void*  prodsp_create(double rate, int max_frames)
//   void   prodsp_destroy(void*)
//   int    prodsp_configure(void*, const ExternalConfig*, char* err, int err_len)    0 = ok
//   void   prodsp_bypass(void*, int on)                            the input at the same delay
//   void   prodsp_input_gain(void*, double)                        the volume applied before the stage
//   void   prodsp_process(void*, double* stereo_interleaved, int frames)            in place
//   void   prodsp_reset(void*)
//   int    prodsp_latency(const void*)                             frames; may grow while playing
//   double prodsp_max_gain_db(const void*)
//
// configure and bypass run on one control thread; process and reset on the audio thread, never allocating
// or locking; latency on any thread. configure may take tens of milliseconds (it designs filters, reads an
// impulse response), so this block runs it on a thread of its own: set_params() only hands the parameters
// over and never blocks. The settings given before prepare() are configured there, before the first sample,
// so a new stage starts with its full delay in place. The stage's delay is its latency, read each time (it grows once when a linear-phase
// EQ is turned on, through a muted transition; it shrinks only at reset()). Stereo only: any other channel
// count, or a library that does not load, passes the samples through.

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "daphne/dsp/block.h"

namespace daphne::dsp {

struct ExternalBand {
    int type = 0;            // 0 peak, 1 low shelf, 2 high shelf, 3 low pass, 4 high pass (Q for the shelves too);
                             // bands also 5 notch, 6 band-pass, 7 tilt, 8 / 9 low / high pass of slope q dB / octave
    int ch = 0;              // 0 left, 1 right, 2 mid, 3 side, 4 both (bands; the linear-phase ones are on both)
    double freq = 1000.0, gain_db = 0.0, q = 0.7071;
};

struct ExternalParams {
    std::vector<ExternalBand> bands;    // on one channel or mid / side
    std::vector<ExternalBand> linear;   // both channels, as one linear-phase FIR
    std::string ir_path;                // impulse response (.wav, UTF-8); empty: none
    double ir_gain_db = 0.0;
    bool comp = false;                  // three-band compressor
    double comp_lo = 200.0, comp_hi = 3000.0, comp_attack_ms = 10.0, comp_release_ms = 150.0;
    double comp_thr_db[3] = {-24, -24, -24}, comp_ratio[3] = {2, 2, 2}, comp_makeup_db[3] = {0, 0, 0};
    bool auto_preamp = true;            // the stage takes its own largest boost off
    bool space = false;                 // virtual speakers: a head (.dahrtf, UTF-8), each speaker's angle, the room
    std::string hrtf_path;
    double space_angle = 30.0, space_room = 0.3, space_amount = 0.4, space_head = 1.0;
    bool space_speakers = false;        // real loudspeakers' tone (otherwise the centre keeps the original tone)
    bool bypass = false;                // the input at the same delay (the host's DSP off, or hold-to-compare)
    double input_gain = 1.0;            // the volume the chain applies before the stage (its compressor divides it out)
};

class External final : public Block {
public:
    // lib: the library's path (UTF-8). It is loaded once per process and never unloaded.
    explicit External(std::string lib);
    ~External() override;

    // Any (one) control thread, any time; never blocks the audio thread.
    void set_params(const ExternalParams& p);

    void prepare(const Format& in) override;
    Format output_format() const override { return fmt_; }
    int process(const double* in, int frames, double* out) override;
    int latency_frames() const override;
    void reset() override;
    // nothing to do (bypassed, or nothing switched on): the input as it is, at the same delay, so the host's report
    // lists no DSP and keeps bit-perfect
    bool is_identity() const override { return stage_ == nullptr || idle_.load(std::memory_order_relaxed); }

    // Why the library or its settings failed ("" when they did not); any thread.
    std::string error() const;
    // The largest gain it applies (dB; 0 with auto_preamp), for the host's clipping protection.
    double max_gain_db() const;

    struct Api;   // the library's functions

private:
    void worker();
    void apply(const ExternalParams& p);   // configure: the worker, or prepare() before the first sample

    std::string lib_;
    const Api* api_ = nullptr;
    void* stage_ = nullptr;
    Format fmt_{};
    // control: the newest parameters, configured by the worker thread
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::unique_ptr<ExternalParams> pending_;
    bool quit_ = false;
    std::string error_;
    std::atomic<bool> idle_{false};   // the newest parameters do nothing (set_params)
    std::thread thread_;
};

}  // namespace daphne::dsp

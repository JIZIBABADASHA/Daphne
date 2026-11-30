// A stand-in for a host's stage library (dsp/external.h, the prodsp C ABI 1) for the tests: a broadband gain (the
// sum of the bands' gains), a delay of 64 frames, 64 more with any linear-phase band (taken at a reset or before the
// first sample, as the real one settles a fresh stream), unity while bypassed. "bad" as the IR path is refused.
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#if defined(_WIN32)
#define STAGE_API extern "C" __declspec(dllexport)
#else
#define STAGE_API extern "C" __attribute__((visibility("default")))
#endif

namespace {
struct Band { int type, ch; double freq, gain_db, q; };
struct Config {
    int size, n_bands; const Band* bands; int n_linear; const Band* linear; const char* ir_path; double ir_gain_db;
    int comp; double lo, hi, attack, release, thr[3], ratio[3], makeup[3]; int auto_preamp;
};
struct Stage {
    std::mutex m;
    double want_gain = 1, gain = 1; int want_delay = 64, delay = 64; bool pending = false;
    bool bypass = false; double input_gain = 1; long long clock = 0;
    std::vector<double> ring; size_t at = 0;
};
double g_input_gain = 1;
}  // namespace

STAGE_API int prodsp_abi() { return 1; }
STAGE_API void* prodsp_create(double, int) { auto* s = new Stage; s->ring.assign(2 * 256, 0.0); return s; }
STAGE_API void prodsp_destroy(void* p) { delete static_cast<Stage*>(p); }
STAGE_API int prodsp_configure(void* p, const Config* c, char* err, int len) {
    auto* s = static_cast<Stage*>(p);
    if (c->ir_path && std::strcmp(c->ir_path, "bad") == 0) { std::strncpy(err, "IR file not found", size_t(len)); return -1; }
    double db = 0;
    for (int i = 0; i < c->n_bands; ++i) db += c->bands[i].gain_db;
    std::lock_guard<std::mutex> l(s->m);
    s->want_gain = std::pow(10.0, db / 20.0); s->want_delay = 64 + (c->n_linear > 0 ? 64 : 0); s->pending = true;
    return 0;
}
STAGE_API void prodsp_bypass(void* p, int on) { static_cast<Stage*>(p)->bypass = on != 0; }
STAGE_API void prodsp_input_gain(void* p, double g) { static_cast<Stage*>(p)->input_gain = g; g_input_gain = g; }
STAGE_API double prodsp_test_input_gain() { return g_input_gain; }
static void adopt(Stage* s, bool delay) {
    std::lock_guard<std::mutex> l(s->m);
    if (!s->pending) return;
    s->gain = s->want_gain;
    if (delay) s->delay = s->want_delay;
    s->pending = false;
}
STAGE_API void prodsp_reset(void* p) {
    auto* s = static_cast<Stage*>(p);
    adopt(s, true);
    std::fill(s->ring.begin(), s->ring.end(), 0.0); s->at = 0; s->clock = 0;
}
STAGE_API void prodsp_process(void* p, double* buf, int frames) {
    auto* s = static_cast<Stage*>(p);
    adopt(s, s->clock == 0);
    const size_t n = s->ring.size() / 2;
    for (int i = 0; i < frames; ++i) {
        const double g = s->bypass ? 1.0 : s->gain;
        const size_t w = s->at, r = (s->at + n - size_t(s->delay)) % n;
        s->ring[2 * w] = buf[2 * i] * g; s->ring[2 * w + 1] = buf[2 * i + 1] * g;
        buf[2 * i] = s->ring[2 * r]; buf[2 * i + 1] = s->ring[2 * r + 1];
        s->at = (s->at + 1) % n;
    }
    s->clock += frames;
}
STAGE_API int prodsp_latency(const void* p) { return static_cast<const Stage*>(p)->delay; }
STAGE_API double prodsp_max_gain_db(const void*) { return 0; }

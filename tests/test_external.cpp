#include <catch_amalgamated.hpp>

#include <chrono>
#include <cmath>
#include <string>
#include <thread>
#include <vector>

#include "daphne/dsp/external.h"
#include "daphne/engine/chain.h"
#include "daphne/engine/settings.h"
#include "daphne/platform/platform.h"

using namespace daphne;

// DAPHNE_TEST_STAGE: the stand-in library (test_stage_lib.cpp): the bands' gains summed, a 64-frame delay, 64 more
// with a linear-phase band, unity in bypass

namespace {

std::vector<double> impulse(int frames, int at = 0) {
    std::vector<double> x(2 * size_t(frames), 0.0);
    x[2 * size_t(at)] = x[2 * size_t(at) + 1] = 1.0;
    return x;
}
int peak_at(const std::vector<double>& y) {
    int best = -1;
    double m = 0;
    for (size_t i = 0; i < y.size() / 2; ++i)
        if (std::abs(y[2 * i]) > m) m = std::abs(y[2 * i]), best = int(i);
    return best;
}
double peak(const std::vector<double>& y) {
    double m = 0;
    for (double v : y) m = std::max(m, std::abs(v));
    return m;
}
dsp::ExternalParams gain_db(double db) {
    dsp::ExternalParams p;
    dsp::ExternalBand b;
    b.gain_db = db;
    p.bands.push_back(b);
    return p;
}
// the worker thread configures: wait until a change shows up (at most 2 s)
template <class F>
bool eventually(F f) {
    for (int i = 0; i < 400; ++i) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

}  // namespace

TEST_CASE("External: a library that does not load passes the samples through", "[external]") {
    dsp::External e("/nonexistent/libnothing.so");
    e.prepare({48000, 2, 512});
    CHECK(e.is_identity());
    CHECK(e.latency_frames() == 0);
    CHECK_FALSE(e.error().empty());
    auto x = impulse(512, 3), y = x;
    REQUIRE(e.process(x.data(), 512, y.data()) == 512);
    CHECK(x == y);
}

TEST_CASE("External: the first settings are in place before the first sample, later ones on its own thread", "[external]") {
    dsp::External e(DAPHNE_TEST_STAGE);
    REQUIRE(e.error().empty());
    auto p = gain_db(-6.0206);
    p.linear.push_back({});   // a linear-phase band: the stand-in's delay is 128
    e.set_params(p);
    e.prepare({48000, 2, 512});
    CHECK_FALSE(e.is_identity());
    CHECK(e.latency_frames() == 128);   // settled at once, no growth while playing
    auto y = impulse(512);
    e.process(y.data(), 512, y.data());
    CHECK(peak_at(y) == 128);
    CHECK(std::abs(peak(y) - 0.5) < 1e-6);
    // a change: configured by the worker, taken at the next process()
    e.set_params(gain_db(0.0));
    CHECK(eventually([&] {
        auto z = impulse(512);
        e.process(z.data(), 512, z.data());
        e.reset();
        auto w = impulse(512);
        e.process(w.data(), 512, w.data());
        return std::abs(peak(w) - 1.0) < 1e-6;
    }));
    // an error is reported, the stage keeps playing
    auto bad = gain_db(0);
    bad.ir_path = "bad";
    e.set_params(bad);
    CHECK(eventually([&] { return e.error() == "IR file not found"; }));
}

TEST_CASE("External: bypass and the volume before the stage", "[external]") {
    dsp::External e(DAPHNE_TEST_STAGE);
    auto p = gain_db(-6.0206);
    p.bypass = true;
    p.input_gain = 0.25;
    e.set_params(p);
    e.prepare({44100, 2, 256});
    auto y = impulse(256);
    e.process(y.data(), 256, y.data());
    CHECK(peak_at(y) == 64);
    CHECK(std::abs(peak(y) - 1.0) < 1e-12);   // bypassed: the input's samples, later
    auto ig = reinterpret_cast<double (*)()>(platform::library_symbol(platform::load_library(platform::path_from_utf8(DAPHNE_TEST_STAGE), nullptr), "prodsp_test_input_gain"));
    REQUIRE(ig);
    CHECK(ig() == 0.25);
}

TEST_CASE("External: mono passes through", "[external]") {
    dsp::External e(DAPHNE_TEST_STAGE);
    e.set_params(gain_db(-6));
    e.prepare({48000, 1, 256});
    CHECK(e.is_identity());
    std::vector<double> x(256, 0.5), y(256);
    e.process(x.data(), 256, y.data());
    CHECK(x == y);
}

namespace {
AudioInfo src16() {
    AudioInfo a;
    a.rate = 44100, a.channels = 2, a.bits = 16, a.lossless_int = true, a.codec = "test";
    return a;
}
DeviceFormat dev24() {
    DeviceFormat f;
    f.rate = 44100, f.channels = 2, f.type = SampleType::Int24In32, f.container_bits = 32, f.valid_bits = 24;
    return f;
}
}  // namespace

TEST_CASE("Chain: the host's stage after the channel tools, before the channel limiter", "[external][chain]") {
    Settings s;
    s.stage.lib = DAPHNE_TEST_STAGE;
    s.stage.bands = {{"PK", 1000.0, 1.0, -6.0206, "L"}};
    s.stage.linear = {{"PK", 1000.0, 1.0, 3.0, "L"}};
    s.channel.swap = true;
    s.channel.limiter = true;
    DspChain c;
    std::string e;
    REQUIRE(c.build(s, src16(), dev24(), 1024, &e));
    CHECK(c.stages() == std::vector<std::string>{"channel", "stage", "limiter", "quantizer"});
    CHECK(c.content_delay() == 128);   // its delay counts (the clock and the seek skip it)
    // settings of the stage change in place; another library is another chain
    Settings t = s;
    t.stage.bands[0].gain_db = 0;
    t.stage.comp = true;
    CHECK(c.update(t));
    t.stage.lib = "/elsewhere/libstage.so";
    CHECK_FALSE(c.update(t));
    // the settings read back from JSON
    const auto back = settings_from_json(settings_to_json(s));
    CHECK(back.ok());
    CHECK(back.settings.stage.lib == s.stage.lib);
    CHECK(back.settings.stage.bands.size() == 1);
    CHECK(back.settings.stage.linear.size() == 1);
    CHECK(back.settings.stage.bands[0].ch == "L");
}

TEST_CASE("Chain: a bypassed stage keeps a fitting source bit-perfect", "[external][chain]") {
    Settings s;
    s.stage.lib = DAPHNE_TEST_STAGE;
    s.stage.bypass = true;
    DspChain c;
    std::string e;
    REQUIRE(c.build(s, src16(), dev24(), 1024, &e));
    // no quantizer: the samples come out as they went in; the bypassed stage is not listed as DSP (bit-perfect)
    CHECK(c.stages().empty());
    CHECK(c.transparent());
    std::vector<double> x(2 * 1024), y(2 * 1024);
    for (size_t i = 0; i < x.size(); ++i) x[i] = std::round(std::sin(0.01 * double(i)) * 32767.0) / 32768.0;
    REQUIRE(c.process(x.data(), 1024, y.data()) == 1024);
    for (size_t i = 0; i + 2 * 64 < x.size(); ++i) REQUIRE(y[i + 2 * 64] == x[i]);
    // the stage on again: the samples change, a quantizer is needed: another chain
    Settings t = s;
    {   // on, but nothing switched on in it: still nothing to do
        DspChain d;
        Settings u = s;
        u.stage.bypass = false;
        REQUIRE(d.build(u, src16(), dev24(), 1024, &e));
        CHECK(d.stages() == std::vector<std::string>{"quantizer"});   // (the settings ask for one: the stage is on)
        u.stage.comp = true;
        d.update(u);
        CHECK(d.stages() == std::vector<std::string>{"stage", "quantizer"});
    }
    t.stage.bypass = false;
    CHECK_FALSE(c.update(t));
}

TEST_CASE("Settings: the stage's pro EQ band types and both-channel bands", "[external]") {
    const auto r = settings_from_string(R"({"stage":{"lib":"x","bands":[
        {"type":"LPN","f":8000,"q":48,"gain_db":0,"ch":"LR"},{"type":"NOTCH","f":50,"q":8,"gain_db":0,"ch":"L"},
        {"type":"BP","f":1000,"q":1,"gain_db":0,"ch":"S"},{"type":"TILT","f":1000,"q":0.5,"gain_db":3,"ch":"M"}]}})");
    REQUIRE(r.ok());
    CHECK(r.diagnostics.empty());
    REQUIRE(r.settings.stage.bands.size() == 4);
    CHECK(r.settings.stage.bands[0].type == "LPN");
    CHECK(r.settings.stage.bands[0].q == 48.0);
    CHECK(r.settings.stage.bands[0].ch == "LR");
    // the linear-phase list keeps the basic types
    const auto bad = settings_from_string(R"({"stage":{"lib":"x","linear":[{"type":"NOTCH","f":50,"q":8,"gain_db":0}]}})");
    CHECK_FALSE(bad.diagnostics.empty());
}

TEST_CASE("Settings: the stage as MIKU's adapters write it", "[external]") {
    // src/Daphne.Extension/DaphneOptions.cs Stage() and miku/settings-map.js stageOf()
    const auto r = settings_from_string(R"({"stage":{"lib":"C:\\x\\prodsp.dll","bypass":false,
        "bands":[{"type":"PK","f":3000,"q":1,"gain_db":-2,"ch":"M"}],"linear":[{"type":"LSC","f":100,"q":0.7,"gain_db":3}],
        "ir":{"path":"C:\\ir.wav","gain_db":-3},
        "comp":{"enabled":true,"lo":200,"hi":3000,"attack_ms":10,"release_ms":150,
                "bands":[{"thr_db":-24,"ratio":2,"makeup_db":0},{"thr_db":-30,"ratio":4,"makeup_db":1},{"thr_db":-24,"ratio":2,"makeup_db":0}]},
        "auto_preamp":true}})");
    REQUIRE(r.ok());
    CHECK(r.diagnostics.empty());
    const StageSettings& s = r.settings.stage;
    CHECK(s.lib == "C:\\x\\prodsp.dll");
    CHECK(s.bands.size() == 1);
    CHECK(s.bands[0].ch == "M");
    CHECK(s.linear.size() == 1);
    CHECK(s.linear[0].type == "LSC");
    CHECK(s.ir_path == "C:\\ir.wav");
    CHECK(s.comp);
    CHECK(s.comp_ratio[1] == 4);
    CHECK_FALSE(s.space);
    // the virtual speakers, and back out as written
    const auto sp = settings_from_string(R"({"stage":{"lib":"x","space":{"enabled":true,"hrtf":"C:\\h\\sadie-d1.dahrtf","angle":35,"room":0.5,
        "amount":0.25,"head":1.1,"timbre":"speakers"}}})");
    REQUIRE(sp.ok());
    CHECK(sp.settings.stage.space);
    CHECK(sp.settings.stage.hrtf_path == "C:\\h\\sadie-d1.dahrtf");
    CHECK(sp.settings.stage.space_angle == 35);
    CHECK(sp.settings.stage.space_head == 1.1);
    CHECK(sp.settings.stage.space_timbre == "speakers");
    const auto again = settings_from_string(settings_to_json(sp.settings).dump());
    REQUIRE(again.ok());
    CHECK(again.settings.stage.space_amount == 0.25);
    CHECK_FALSE(settings_from_string(R"({"stage":{"lib":"x","space":{"timbre":"loud"}}})").ok());
    CHECK_FALSE(settings_from_string(R"({"stage":{"lib":"x","space":{"angle":90}}})").ok());
    // a bad band is reported, the rest kept
    const auto bad = settings_from_string(R"({"stage":{"lib":"x","bands":[{"type":"XX","f":1000,"q":1,"gain_db":1,"ch":"L"},{"type":"PK","f":1000,"q":1,"gain_db":1,"ch":"Q"}]}})");
    CHECK_FALSE(bad.ok());
    CHECK(bad.settings.stage.bands.empty());
}

TEST_CASE("Chain: the stage's delay is pushed out at the end of the stream", "[external][chain]") {
    // pcm_stream.cpp: at the end the player feeds content_delay() frames of zeros, so the last input sample leaves
    Settings s;
    s.stage.lib = DAPHNE_TEST_STAGE;
    s.stage.linear = {{"PK", 1000.0, 1.0, 3.0, "L"}};   // the stand-in's delay: 128
    DspChain c;
    std::string e;
    AudioInfo a;
    a.rate = 48000, a.channels = 2, a.bits = 0, a.codec = "test";
    DeviceFormat d;
    d.rate = 48000, d.channels = 2, d.type = SampleType::Float64, d.container_bits = 64, d.valid_bits = 64;
    REQUIRE(c.build(s, a, d, 256, &e));
    REQUIRE(c.content_delay() == 128);
    std::vector<double> x(2 * 256, 0.0), y(2 * 256, 0.0);
    x[2 * 255] = x[2 * 255 + 1] = 0.5;   // the stream's last sample
    REQUIRE(c.process(x.data(), 256, y.data()) == 256);
    CHECK(peak(y) == 0.0);               // still inside the stage
    std::vector<double> z(2 * size_t(c.content_delay()), 0.0), t(z.size(), 0.0);
    REQUIRE(c.process(z.data(), c.content_delay(), t.data()) == c.content_delay());
    CHECK(std::abs(t[t.size() - 2] - 0.5) < 1e-12);   // the tail's last frame is the stream's last sample
}

#include <catch_amalgamated.hpp>

#include <cmath>
#include <vector>

#include "daphne/dsp/channel.h"
#include "daphne/engine/settings.h"
#include "daphne/engine/stages.h"

using daphne::dsp::Channel;
using daphne::dsp::ChannelParams;

namespace {
std::vector<double> stereo(int frames) {
    std::vector<double> v(2 * static_cast<size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        v[2 * i] = 0.6 * std::sin(0.05 * i);
        v[2 * i + 1] = 0.2 * std::cos(0.031 * i);
    }
    return v;
}
// a block prepared with these parameters from the start (no ramp)
std::vector<double> run(const ChannelParams& p, const std::vector<double>& in, int rate = 48000) {
    Channel c;
    c.set_params(p);
    const int frames = static_cast<int>(in.size() / 2);
    c.prepare({rate, 2, frames});
    std::vector<double> out(in.size());
    REQUIRE(c.process(in.data(), frames, out.data()) == frames);
    return out;
}
}  // namespace

TEST_CASE("Channel: the defaults are a bit-exact identity", "[channel]") {
    const auto in = stereo(512);
    Channel c;
    c.prepare({48000, 2, 512});
    CHECK(c.is_identity());
    CHECK(run(ChannelParams{}, in) == in);
}

TEST_CASE("Channel: mono, swap, width, balance, invert", "[channel]") {
    const auto in = stereo(256);
    ChannelParams p;
    p.mono = true;
    auto o = run(p, in);
    for (int i = 0; i < 256; ++i) {
        REQUIRE(o[2 * i] == Catch::Approx((in[2 * i] + in[2 * i + 1]) / 2).margin(1e-15));
        REQUIRE(o[2 * i] == o[2 * i + 1]);
    }
    p = {};
    p.swap = true;
    o = run(p, in);
    for (int i = 0; i < 256; ++i) {
        REQUIRE(o[2 * i] == in[2 * i + 1]);
        REQUIRE(o[2 * i + 1] == in[2 * i]);
    }
    p = {};
    p.width = 1.5;
    o = run(p, in);
    for (int i = 0; i < 256; ++i) {
        const double m = (in[2 * i] + in[2 * i + 1]) / 2, s = (in[2 * i] - in[2 * i + 1]) / 2 * 1.5;
        REQUIRE(o[2 * i] == Catch::Approx(m + s).margin(1e-15));
        REQUIRE(o[2 * i + 1] == Catch::Approx(m - s).margin(1e-15));
    }
    p = {};
    p.balance = 0.25;
    p.invert = true;
    o = run(p, in);
    for (int i = 0; i < 256; ++i) {
        REQUIRE(o[2 * i] == Catch::Approx(-0.75 * in[2 * i]));
        REQUIRE(o[2 * i + 1] == -in[2 * i + 1]);
    }
}

TEST_CASE("Channel: a delay per channel", "[channel]") {
    const auto in = stereo(480);
    ChannelParams p;
    p.delay_l_ms = 1.0;   // 48 frames
    const auto o = run(p, in);
    for (int i = 0; i < 48; ++i) REQUIRE(o[2 * i] == 0.0);
    for (int i = 48; i < 480; ++i) REQUIRE(o[2 * i] == in[2 * (i - 48)]);
    for (int i = 0; i < 480; ++i) REQUIRE(o[2 * i + 1] == in[2 * i + 1]);
}

TEST_CASE("Channel: a live delay change keeps both channels audible", "[channel]") {
    constexpr int frames = 1024;
    Channel c;
    c.prepare({48000, 2, frames});
    std::vector<double> in(2 * frames, 0.5), out(2 * frames);
    c.process(in.data(), 16, out.data());
    ChannelParams p;
    p.delay_l_ms = 20.0;
    c.set_params(p);
    for (int block = 0; block < 2; ++block) {
        c.process(in.data(), frames, out.data());
        CHECK(out == in);
    }
    c.set_params({});
    c.process(in.data(), frames, out.data());
    CHECK(out == in);
    CHECK(c.is_identity());
}

TEST_CASE("Channel: the limiter keeps peaks at -1 dBFS", "[channel]") {
    std::vector<double> in(2 * 4800);
    for (int i = 0; i < 4800; ++i) in[2 * i] = in[2 * i + 1] = 1.5 * std::sin(0.03 * i);
    ChannelParams p;
    p.limiter = true;
    const auto o = run(p, in);
    for (double v : o) REQUIRE(std::abs(v) <= Channel::kCeiling + 1e-12);
    Channel c;
    c.set_params(p);
    c.prepare({48000, 2, 16});
    CHECK_FALSE(c.is_identity());
}

TEST_CASE("Channel: disabling the limiter releases gain smoothly", "[channel]") {
    Channel c;
    ChannelParams p;
    p.limiter = true;
    c.set_params(p);
    c.prepare({48000, 2, 16});
    std::vector<double> in(32, 0.99), out(32);
    c.process(in.data(), 16, out.data());
    c.set_params({});
    c.process(in.data(), 16, out.data());
    CHECK(out[0] == Catch::Approx(Channel::kCeiling).margin(0.0001));
    CHECK(out.back() > out.front());
}

TEST_CASE("Channel: a change ramps instead of stepping", "[channel]") {
    Channel c(10.0);   // 480 frames
    c.prepare({48000, 2, 4800});
    std::vector<double> in(2 * 4800, 0.5), out(2 * 4800);
    for (int i = 0; i < 4800; ++i) in[2 * i + 1] = -0.5;
    ChannelParams p;
    p.swap = true;
    c.set_params(p);
    c.process(in.data(), 4800, out.data());
    for (int i = 1; i < 4800; ++i) REQUIRE(std::abs(out[2 * i] - out[2 * i - 2]) < 0.01);
    CHECK(out[2 * 479] == Catch::Approx(-0.5));
    CHECK(out[2 * 4799] == -0.5);
}

TEST_CASE("Channel: other channel counts pass through", "[channel]") {
    Channel c;
    ChannelParams p;
    p.swap = true;
    p.limiter = true;
    c.set_params(p);
    c.prepare({48000, 1, 64});
    std::vector<double> in(64, 2.0), out(64);
    c.process(in.data(), 64, out.data());
    CHECK(in == out);
    CHECK(c.is_identity());
}

TEST_CASE("Channel: settings read and written", "[channel]") {
    const auto j = nlohmann::json::parse(R"({"channel": {"width": 1.5, "mono": false, "swap": true, "balance": -0.3, "invert": true,
                                           "delay_l_ms": 2, "delay_r_ms": 0, "limiter": true}})");
    const auto r = daphne::settings_from_json(j);
    CHECK(r.diagnostics.empty());
    CHECK(r.settings.channel.width == 1.5);
    CHECK(r.settings.channel.swap);
    CHECK(r.settings.channel.balance == -0.3);
    CHECK(r.settings.channel.delay_l_ms == 2.0);
    CHECK(r.settings.channel.limiter);
    CHECK(daphne::channel_on(r.settings.channel));
    CHECK_FALSE(daphne::channel_on(daphne::ChannelSettings{}));
    const auto back = daphne::settings_from_json(daphne::settings_to_json(r.settings));
    CHECK(back.settings.channel.delay_l_ms == 2.0);
    CHECK(back.settings.channel.invert);
}

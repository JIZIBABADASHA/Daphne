#include <catch_amalgamated.hpp>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <vector>

#include "daphne/dsp/pro.h"
#include "daphne/engine/settings.h"
#include "daphne/engine/stages.h"

using daphne::dsp::Pro;
using daphne::dsp::ProBand;
using daphne::dsp::ProParams;
namespace pro = daphne::dsp::pro;

namespace {
std::vector<double> noise(int frames, unsigned seed = 1) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> u(-0.5, 0.5);
    std::vector<double> v(2 * static_cast<size_t>(frames));
    for (double& x : v) x = u(rng);
    return v;
}
std::vector<double> run(Pro& p, const std::vector<double>& in, int block = 480) {
    std::vector<double> out(in.size());
    const int frames = static_cast<int>(in.size() / 2);
    for (int at = 0; at < frames; at += block) {
        const int n = std::min(block, frames - at);
        REQUIRE(p.process(in.data() + 2 * at, n, out.data() + 2 * at) == n);
    }
    return out;
}
double rms(const std::vector<double>& v, int ch, int from) {
    double s = 0;
    int n = 0;
    for (size_t i = 2 * static_cast<size_t>(from) + ch; i < v.size(); i += 2) s += v[i] * v[i], ++n;
    return std::sqrt(s / std::max(1, n));
}
}  // namespace

TEST_CASE("Pro: partitioned convolution equals direct convolution", "[pro]") {
    std::mt19937 rng(3);
    std::uniform_real_distribution<double> u(-0.1, 0.1);
    std::vector<double> hl(3000), hr(3000);
    for (double& x : hl) x = u(rng);
    for (double& x : hr) x = u(rng);
    auto k = pro::Kernel::fromTaps(hl, hr, 48000, 0);
    pro::ConvState spare(k->B, k->P);
    pro::Convolver c;
    c.set_kernel(k.get(), &spare);
    REQUIRE(c.running());
    const auto x = noise(12000);
    std::vector<double> y(x.size());
    for (size_t i = 0; i < x.size(); i += 2) {
        double l = x[i], r = x[i + 1];
        c.process(l, r);
        y[i] = l, y[i + 1] = r;
    }
    double err = 0;
    const int B = k->B;
    for (int i = 4 * B; i < 12000; ++i) {
        const int t = i - B;
        double dl = 0, dr = 0;
        for (int j = 0; j < 3000 && j <= t; ++j) dl += hl[j] * x[2 * (t - j)], dr += hr[j] * x[2 * (t - j) + 1];
        err = std::max({err, std::abs(dl - y[2 * i]), std::abs(dr - y[2 * i + 1])});
    }
    CHECK(err < 1e-12);
}

TEST_CASE("Pro: the compressor's three bands sum flat", "[pro]") {
    const double bands[3][3] = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
    auto p = pro::CompParams::build(200, 4000, 10, 150, bands, 48000);
    pro::Compressor c;
    c.set(p.get());
    for (int i = 0; i < 3000; ++i) {
        double l = 0, r = 0;
        c.process(l, r);
    }
    const int N = 1 << 15;
    std::vector<double> re(N), im(N);
    for (int i = 0; i < N; ++i) {
        double l = i == 0 ? 1e-3 : 0.0, r = l;
        c.process(l, r);
        re[i] = l * 1e3;
    }
    pro::FftTables::get(N)->transform(re.data(), im.data(), false);
    double dev = 0;
    for (int i = 10; i < N / 2; ++i) dev = std::max(dev, std::abs(10 * std::log10(re[i] * re[i] + im[i] * im[i])));
    CHECK(dev < 0.01);
}

TEST_CASE("Pro: a band on one channel or on the side", "[pro]") {
    Pro p(48000);
    ProParams q;
    q.auto_preamp = false;
    q.bands = {{"PK", 1000, 6.0, 1.0, 'L'}};
    p.set_params(q);
    p.prepare({48000, 2, 480});
    std::vector<double> in(2 * 48000);
    for (int i = 0; i < 48000; ++i) in[2 * i] = in[2 * i + 1] = 0.25 * std::sin(2 * M_PI * 1000 * i / 48000.0);
    auto out = run(p, in);
    CHECK(rms(out, 0, 24000) / rms(in, 0, 24000) == Catch::Approx(std::pow(10, 6.0 / 20)).epsilon(0.01));
    CHECK(rms(out, 1, 24000) / rms(in, 1, 24000) == Catch::Approx(1.0).epsilon(1e-9));

    Pro s(48000);
    q.bands = {{"HSC", 20, -60.0, 0.7, 'S'}};   // the side turned down by 60 dB everywhere
    s.set_params(q);
    s.prepare({48000, 2, 480});
    auto x = noise(48000);
    for (int i = 0; i < 48000; ++i) x[2 * i + 1] = x[2 * i];   // mid only: unchanged
    auto y = run(s, x);
    CHECK(rms(y, 0, 24000) == Catch::Approx(rms(x, 0, 24000)).epsilon(0.01));
}

TEST_CASE("Pro: linear-phase EQ has the analog curve's gain and half its length as delay", "[pro]") {
    Pro p(48000);
    ProParams q;
    q.auto_preamp = false;
    q.linear = {{"PK", 1000, 6.0, 1.0, 'L'}};
    p.set_params(q);
    p.prepare({48000, 2, 480});
    const int lat = p.latency_frames();
    CHECK(lat == 8192 + pro::blockFor(48000));
    std::vector<double> in(2 * 96000);
    for (int i = 0; i < 96000; ++i) in[2 * i] = in[2 * i + 1] = 0.2 * std::sin(2 * M_PI * 1000 * i / 48000.0);
    auto out = run(p, in);
    CHECK(rms(out, 0, 60000) / rms(in, 0, 60000) == Catch::Approx(2.0).epsilon(0.01));
    CHECK(!p.is_identity());
}

TEST_CASE("Pro: no step on a change, a switch on or off", "[pro]") {
    Pro p(48000);
    p.prepare({48000, 2, 480});
    const int frames = 48000 * 2;
    std::vector<double> in(2 * static_cast<size_t>(frames)), out(in.size());
    for (int i = 0; i < frames; ++i) in[2 * i] = in[2 * i + 1] = 0.5 * std::sin(2 * M_PI * 440 * i / 48000.0);
    ProParams a;
    a.bands = {{"PK", 440, 6.0, 1.0, 'L'}};
    a.comp = true;
    ProParams b = a;
    b.bands = {{"PK", 440, -6.0, 1.0, 'L'}, {"PK", 3000, 3.0, 1.0, 'S'}};
    b.linear = {{"PK", 1000, 3.0, 1.0, 'L'}};
    ProParams off;
    for (int at = 0; at < frames; at += 480) {
        if (at == 9600) p.set_params(a);
        if (at == 38400) p.set_params(b);
        if (at == 67200) p.set_params(off);
        p.process(in.data() + 2 * at, 480, out.data() + 2 * at);
    }
    double step = 0, own = 0;
    for (int i = 1; i < frames; ++i) {
        step = std::max(step, std::abs(out[2 * i] - out[2 * i - 2]));
        own = std::max(own, std::abs(in[2 * i] - in[2 * i - 2]));
    }
    CHECK(step < 2.5 * own);   // the sine's own steps at most +6 dB, never a jump
    for (int i = 0; i < 48000; i += 480) p.process(in.data(), 480, out.data());
    CHECK(p.is_identity());
}

TEST_CASE("Pro: an impulse response from a WAV file, resampled", "[pro]") {
    const std::string path = "daphne_test_ir.wav";
    {
        // 16-bit mono, 44.1 kHz: an impulse of 0.5
        std::vector<uint8_t> w = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0,
                                  0x44, 0xAC, 0, 0, 0x88, 0x58, 1, 0, 2, 0, 16, 0, 'd', 'a', 't', 'a', 200, 0, 0, 0};
        w.push_back(0), w.push_back(0x40);
        w.resize(w.size() + 198, 0);
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size()));
    }
    std::vector<double> l, r;
    REQUIRE(Pro::load_ir(path, 48000, l, r));
    CHECK(l.size() == r.size());
    CHECK(std::abs(l.size() - 109.0) <= 80.0);
    double sum = 0;
    for (double x : l) sum += x;
    CHECK(sum == Catch::Approx(0.5).epsilon(0.002));   // the response keeps its gain
    Pro p(48000);
    ProParams q;
    q.ir_path = path;
    p.set_params(q);
    p.prepare({48000, 2, 480});
    CHECK(p.latency_frames() == pro::blockFor(48000));
    std::remove(path.c_str());
    CHECK_FALSE(Pro::load_ir("no such file.wav", 48000, l, r));
}

TEST_CASE("Pro: settings JSON", "[pro]") {
    const auto j = nlohmann::json::parse(R"({"pro": {"bands": [{"type": "PK", "f": 500, "q": 2, "gain_db": 3, "ch": "M"}],
        "linear": [{"type": "LSC", "f": 100, "q": 0.7, "gain_db": 4}], "ir": {"path": "x.wav", "gain_db": -3},
        "comp": {"enabled": true, "lo": 150, "hi": 3500, "attack_ms": 5, "release_ms": 200,
                 "bands": [{"thr_db": -30, "ratio": 3, "makeup_db": 3}, {"thr_db": -28, "ratio": 3, "makeup_db": 4}, {"thr_db": -30, "ratio": 2.5, "makeup_db": 2}]},
        "auto_preamp": true}})");
    auto r = daphne::settings_from_json(j);
    REQUIRE(r.ok());
    const auto& s = r.settings.pro;
    REQUIRE(s.bands.size() == 1);
    CHECK(s.bands[0].ch == "M");
    REQUIRE(s.linear.size() == 1);
    CHECK(s.ir_path == "x.wav");
    CHECK(s.comp);
    CHECK(s.comp_makeup_db[1] == 4);
    CHECK(daphne::pro_on(s));
    auto back = daphne::settings_from_json(daphne::settings_to_json(r.settings));
    REQUIRE(back.ok());
    CHECK(back.settings.pro.comp_ratio[2] == 2.5);
    CHECK_FALSE(daphne::pro_on(daphne::ProSettings{}));
}

TEST_CASE("Pro: switching the linear-phase EQ on leaves no gap", "[pro]") {
    // the wet output holds signal only after the kernel's latency (the block plus half the FIR):
    // until then the dry signal plays, so a switch never drops out
    Pro p(48000);
    p.prepare({48000, 2, 480});
    const int frames = 48000;
    std::vector<double> in(2 * static_cast<size_t>(frames)), out(in.size());
    for (int i = 0; i < frames; ++i) in[2 * i] = in[2 * i + 1] = 0.5 * std::sin(2 * M_PI * 440 * i / 48000.0);
    ProParams q;
    q.auto_preamp = false;
    q.linear = {{"PK", 1000, 0.001, 1.0, 'L'}};
    for (int at = 0; at < frames; at += 480) {
        if (at == 4800) p.set_params(q);
        p.process(in.data() + 2 * at, 480, out.data() + 2 * at);
    }
    double env = 0, low = 1;
    for (int i = 0; i < frames; ++i) {
        env = std::max(std::abs(out[2 * i]), env * 0.999);
        if (i > 4800) low = std::min(low, env);
    }
    CHECK(low > 0.3);
}

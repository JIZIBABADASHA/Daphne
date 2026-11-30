#include "daphne/engine/stages.h"

#include <algorithm>
#include <cmath>

namespace daphne {

std::vector<dsp::PeqBand> peq_bands(const EqSettings& s) {
    std::vector<dsp::PeqBand> out;
    out.reserve(s.bands.size());
    for (const EqBand& b : s.bands)
        out.push_back({b.on, static_cast<dsp::PeqType>(static_cast<int>(b.type)), b.f, b.gain_db, b.q});
    return out;
}

std::unique_ptr<dsp::PeqParams> make_peq_params(const EqSettings& s, double fs) {
    auto p = std::make_unique<dsp::PeqParams>();
    const auto bands = peq_bands(s);
    p->sections = dsp::design_peq(bands, fs);
    if (p->sections.size() > static_cast<size_t>(dsp::Peq::kMaxSections)) p->sections.resize(dsp::Peq::kMaxSections);
    double pre = dsp::peq_auto_preamp_db(bands, p->sections, fs);
    if (s.preamp_db) pre = std::min(*s.preamp_db, pre);
    p->preamp = std::pow(10.0, pre / 20.0);
    p->enabled = s.enabled && !p->sections.empty();
    return p;
}

void configure_crossfeed(dsp::Crossfeed& c, const CrossfeedSettings& s) { c.set_params(s.enabled, s.amount, s.fc); }

void configure_channel(dsp::Channel& c, const ChannelSettings& s) {
    dsp::ChannelParams p;
    p.width = s.width, p.mono = s.mono, p.swap = s.swap, p.balance = s.balance, p.invert = s.invert;
    p.delay_l_ms = s.delay_l_ms, p.delay_r_ms = s.delay_r_ms, p.limiter = s.limiter;
    c.set_params(p);
}

void configure_pro(dsp::Pro& p, const ProSettings& s) {
    dsp::ProParams q;
    auto band = [](const ProBandSettings& b) {
        dsp::ProBand x;
        x.type = b.type, x.freq = b.f, x.gain_db = b.gain_db, x.q = b.q, x.ch = b.ch.empty() ? 'L' : b.ch[0];
        return x;
    };
    for (const auto& b : s.bands) q.bands.push_back(band(b));
    for (const auto& b : s.linear) q.linear.push_back(band(b));
    q.ir_path = s.ir_path, q.ir_gain_db = s.ir_gain_db;
    q.comp = s.comp, q.comp_lo = s.comp_lo, q.comp_hi = s.comp_hi, q.comp_attack_ms = s.comp_attack_ms, q.comp_release_ms = s.comp_release_ms;
    for (int i = 0; i < 3; ++i) q.comp_bands[i][0] = s.comp_thr_db[i], q.comp_bands[i][1] = s.comp_ratio[i], q.comp_bands[i][2] = s.comp_makeup_db[i];
    q.auto_preamp = s.auto_preamp;
    p.set_params(q);
}

bool pro_on(const ProSettings& s) { return !s.bands.empty() || !s.linear.empty() || !s.ir_path.empty() || s.comp; }

bool channel_on(const ChannelSettings& s) {
    dsp::ChannelParams p;
    p.width = s.width, p.mono = s.mono, p.swap = s.swap, p.balance = s.balance, p.invert = s.invert;
    double m[4];
    dsp::Channel::matrix(p, m);
    return !(m[0] == 1.0 && m[1] == 0.0 && m[2] == 0.0 && m[3] == 1.0) || s.delay_l_ms > 0.0 || s.delay_r_ms > 0.0 || s.limiter;
}

}  // namespace daphne

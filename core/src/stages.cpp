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

std::unique_ptr<dsp::PeqParams> make_peq_params(const EqSettings& s, double fs, double room_db, double* peak_db) {
    auto p = std::make_unique<dsp::PeqParams>();
    const auto bands = peq_bands(s);
    p->sections = dsp::design_peq(bands, fs);
    if (p->sections.size() > static_cast<size_t>(dsp::Peq::kMaxSections)) p->sections.resize(dsp::Peq::kMaxSections);
    const double need = dsp::peq_auto_preamp_db(bands, p->sections, fs);   // -(the largest gain + 0.2), or 0
    double pre = std::min(0.0, need + std::max(0.0, room_db));
    if (s.preamp_db) pre = std::min(*s.preamp_db, pre);
    p->preamp = std::pow(10.0, pre / 20.0);
    p->enabled = s.enabled && !p->sections.empty();
    if (peak_db) *peak_db = p->enabled ? pre + std::max(0.0, -need - 0.2) : 0.0;
    return p;
}

void configure_crossfeed(dsp::Crossfeed& c, const CrossfeedSettings& s) {
    c.set_params(s.enabled, s.amount, s.fc, s.model == CrossfeedModel::Bs2b);
}

void configure_channel(dsp::Channel& c, const ChannelSettings& s, double gain) {
    dsp::ChannelParams p;
    p.gain = gain;
    p.width = s.width, p.mono = s.mono, p.swap = s.swap, p.balance = s.balance, p.invert = s.invert;
    p.delay_l_ms = s.delay_l_ms, p.delay_r_ms = s.delay_r_ms, p.limiter = s.limiter;
    c.set_params(p);
}

void configure_stage(dsp::External& e, const Settings& s) {
    const StageSettings& t = s.stage;
    dsp::ExternalParams p;
    auto band = [](const StageBandSettings& b) {
        dsp::ExternalBand x;
        static const char* const kTypes[] = {"PK", "LSC", "HSC", "LP", "HP", "NOTCH", "BP", "TILT", "LPN", "HPN"};
        x.type = 0;
        for (int i = 0; i < 10; ++i) if (b.type == kTypes[i]) x.type = i;
        x.ch = b.ch == "R" ? 1 : b.ch == "M" ? 2 : b.ch == "S" ? 3 : b.ch == "LR" ? 4 : 0;
        x.freq = b.f, x.gain_db = b.gain_db, x.q = b.q;
        return x;
    };
    for (const auto& b : t.bands) p.bands.push_back(band(b));
    for (const auto& b : t.linear) p.linear.push_back(band(b));
    p.ir_path = t.ir_path, p.ir_gain_db = t.ir_gain_db;
    p.comp = t.comp, p.comp_lo = t.comp_lo, p.comp_hi = t.comp_hi, p.comp_attack_ms = t.comp_attack_ms, p.comp_release_ms = t.comp_release_ms;
    for (int i = 0; i < 3; ++i) p.comp_thr_db[i] = t.comp_thr_db[i], p.comp_ratio[i] = t.comp_ratio[i], p.comp_makeup_db[i] = t.comp_makeup_db[i];
    p.auto_preamp = t.auto_preamp;
    p.space = t.space, p.hrtf_path = t.hrtf_path, p.space_angle = t.space_angle, p.space_room = t.space_room;
    p.space_amount = t.space_amount, p.space_head = t.space_head, p.space_speakers = t.space_timbre == "speakers";
    p.bypass = t.bypass;
    // (muted, -100 dB and below: nothing is heard, and the compressor's envelope stays where unmuting finds it)
    p.input_gain = s.volume.mode == VolumeMode::Digital && s.volume.db > -100.0 ? std::pow(10.0, s.volume.db / 20.0) : 1.0;
    e.set_params(p);
}

double width_gain(const Settings& s, double eq_peak_db) {
    const double w = s.channel.mono ? 0.0 : std::isnan(s.channel.width) ? 1.0 : std::clamp(s.channel.width, 0.0, 2.0);
    if (s.eq.preamp_db || w <= 1.0) return 1.0;
    const double over = gain_db(s) + eq_peak_db + 20.0 * std::log10(w) + 0.1;
    return over > 0.0 ? std::pow(10.0, -over / 20.0) : 1.0;
}

bool channel_on(const ChannelSettings& s) {
    dsp::ChannelParams p;
    p.width = s.width, p.mono = s.mono, p.swap = s.swap, p.balance = s.balance, p.invert = s.invert;
    double m[4];
    dsp::Channel::matrix(p, m);
    return !(m[0] == 1.0 && m[1] == 0.0 && m[2] == 0.0 && m[3] == 1.0) || s.delay_l_ms > 0.0 || s.delay_r_ms > 0.0 || s.limiter;
}

}  // namespace daphne

#include "daphne/engine/settings.h"

#include <algorithm>
#include <cstdlib>
#include <initializer_list>
#include <utility>

namespace daphne {
namespace {

using nlohmann::json;

template <class E>
using EnumTable = std::initializer_list<std::pair<const char*, E>>;

const EnumTable<OutputApi> kOutputApi = {
    {"wasapi_exclusive", OutputApi::WasapiExclusive}, {"wasapi_shared", OutputApi::WasapiShared}, {"asio", OutputApi::Asio},
    {"coreaudio_exclusive", OutputApi::CoreAudioExclusive}, {"coreaudio_shared", OutputApi::CoreAudioShared}};
const EnumTable<CoreMode> kCoreMode = {{"pcm", CoreMode::Pcm}, {"dsd", CoreMode::Dsd}};
const EnumTable<CrossfeedModel> kCrossfeedModel = {{"mix", CrossfeedModel::Mix}, {"bs2b", CrossfeedModel::Bs2b}};
const EnumTable<DsdMode> kDsdMode = {{"auto", DsdMode::Auto}, {"native", DsdMode::Native}, {"dop", DsdMode::Dop}, {"pcm", DsdMode::Pcm}};
const EnumTable<FilterPhase> kPhase = {{"linear", FilterPhase::Linear}, {"intermediate", FilterPhase::Intermediate},
                                       {"minimum", FilterPhase::Minimum}, {"custom", FilterPhase::Custom}};
const EnumTable<EqType> kEqType = {{"PK", EqType::PK},       {"LS", EqType::LS},       {"HS", EqType::HS},
                                   {"HP", EqType::HP},       {"HP24", EqType::HP24},   {"LP", EqType::LP},
                                   {"LP24", EqType::LP24},   {"NOTCH", EqType::NOTCH}, {"AP", EqType::AP},
                                   {"BP", EqType::BP}};
const EnumTable<VolumeMode> kVolumeMode = {
    {"digital", VolumeMode::Digital}, {"fixed", VolumeMode::Fixed}};

template <class E>
const char* to_name(const EnumTable<E>& t, E v) {
    for (const auto& [name, e] : t)
        if (e == v) return name;
    return "?";
}

std::string join(const std::string& path, const std::string& key) { return path.empty() ? key : path + "." + key; }

class Reader {
public:
    explicit Reader(std::vector<Diagnostic>& d) : d_(d) {}

    void error(const std::string& path, const std::string& msg) { d_.push_back({Diagnostic::Level::Error, path, msg}); }
    void warn(const std::string& path, const std::string& msg) { d_.push_back({Diagnostic::Level::Warning, path, msg}); }

    // Warn about keys this version does not know (they are ignored).
    void check_keys(const json& o, const std::string& path, std::initializer_list<const char*> known) {
        for (const auto& item : o.items()) {
            // a named reference, not a structured binding: lambdas capture bindings only from clang 16 (Apple clang 15, Xcode 15)
            const std::string& k = item.key();
            if (std::none_of(known.begin(), known.end(), [&](const char* n) { return k == n; }))
                warn(join(path, k), "unknown field (ignored)");
        }
    }

    // Child object, or nullptr when missing. Wrong type is an error.
    const json* object(const json& o, const char* key, const std::string& path) {
        auto it = o.find(key);
        if (it == o.end() || it->is_null()) return nullptr;
        if (!it->is_object()) {
            error(join(path, key), "must be an object");
            return nullptr;
        }
        return &*it;
    }

    void number(const json& o, const char* key, const std::string& path, double& out, double lo, double hi) {
        auto it = o.find(key);
        if (it == o.end()) return;
        if (!it->is_number()) return error(join(path, key), "must be a number");
        const double v = it->get<double>();
        if (!(v >= lo && v <= hi)) return error(join(path, key), range_msg(lo, hi));   // NaN too
        out = v;
    }

    void integer(const json& o, const char* key, const std::string& path, int& out, int lo, int hi,
                 std::initializer_list<int> allowed = {}) {
        auto it = o.find(key);
        if (it == o.end()) return;
        if (!it->is_number_integer()) return error(join(path, key), "must be an integer");
        const long long v = it->get<long long>();
        if (allowed.size() > 0) {
            if (std::find(allowed.begin(), allowed.end(), v) == allowed.end()) {
                std::string msg = "must be one of";
                for (int a : allowed) msg += " " + std::to_string(a);
                return error(join(path, key), msg);
            }
        } else if (v < lo || v > hi) {
            return error(join(path, key), range_msg(lo, hi));
        }
        out = static_cast<int>(v);
    }

    void boolean(const json& o, const char* key, const std::string& path, bool& out) {
        auto it = o.find(key);
        if (it == o.end()) return;
        if (!it->is_boolean()) return error(join(path, key), "must be true or false");
        out = it->get<bool>();
    }

    void string(const json& o, const char* key, const std::string& path, std::string& out) {
        auto it = o.find(key);
        if (it == o.end()) return;
        if (!it->is_string()) return error(join(path, key), "must be a string");
        out = it->get<std::string>();
    }

    template <class E>
    void enumeration(const json& o, const char* key, const std::string& path, E& out, const EnumTable<E>& t) {
        auto it = o.find(key);
        if (it == o.end()) return;
        if (it->is_string()) {
            const auto s = it->get<std::string>();
            for (const auto& [name, e] : t)
                if (s == name) {
                    out = e;
                    return;
                }
        }
        std::string msg = "must be one of";
        for (const auto& [name, e] : t) msg += std::string(" \"") + name + "\"";
        error(join(path, key), msg);
    }

    // "auto" or a number in [lo, hi]; "auto" -> nullopt.
    void auto_or_number(const json& o, const char* key, const std::string& path, std::optional<double>& out, double lo,
                        double hi) {
        auto it = o.find(key);
        if (it == o.end()) return;
        if (it->is_string() && it->get<std::string>() == "auto") {
            out.reset();
            return;
        }
        if (!it->is_number()) return error(join(path, key), "must be \"auto\" or a number");
        const double v = it->get<double>();
        if (!(v >= lo && v <= hi)) return error(join(path, key), range_msg(lo, hi));   // NaN too
        out = v;
    }

private:
    static std::string range_msg(double lo, double hi) {
        auto f = [](double x) {
            std::string s = std::to_string(x);
            s.erase(s.find_last_not_of('0') + 1);
            if (!s.empty() && s.back() == '.') s.pop_back();
            return s;
        };
        return "must be between " + f(lo) + " and " + f(hi);
    }
    std::vector<Diagnostic>& d_;
};

// "native" -> 0, "auto" -> -1, "2x" -> -3, "<Hz>" -> Hz; -2 = invalid.
long rate_value(const std::string& r) {
    if (r == "native") return 0;
    if (r == "auto") return -1;
    if (r == "2x") return -3;
    if (r.empty() || r.size() > 8 || !std::all_of(r.begin(), r.end(), [](char c) { return c >= '0' && c <= '9'; })) return -2;
    const long v = std::strtol(r.c_str(), nullptr, 10);
    return v >= 8000 && v <= 1536000 ? v : -2;
}

void read_output(Reader& r, const json& o, OutputSettings& s) {
    const std::string p = "output";
    r.check_keys(o, p, {"api", "device", "rate", "dsd", "dsd_pcm_lowpass", "dsd_pcm_limiter", "max_dsd", "dsd_lead_in_ms", "buffer_ms"});
    r.enumeration(o, "api", p, s.api, kOutputApi);
    r.string(o, "device", p, s.device);
    std::string rate = s.rate;
    r.string(o, "rate", p, rate);
    if (rate_value(rate) != -2) s.rate = rate;
    else r.error("output.rate", "must be \"native\", \"auto\", \"2x\" or a rate cap in Hz (\"8000\" .. \"1536000\")");
    r.enumeration(o, "dsd", p, s.dsd, kDsdMode);
    r.integer(o, "dsd_pcm_lowpass", p, s.dsd_pcm_lowpass, 0, 0, {24, 30, 50});
    r.boolean(o, "dsd_pcm_limiter", p, s.dsd_pcm_limiter);
    r.integer(o, "max_dsd", p, s.max_dsd, 0, 0, {0, 64, 128, 256, 512});
    r.integer(o, "dsd_lead_in_ms", p, s.dsd_lead_in_ms, 0, 2000);
    r.integer(o, "buffer_ms", p, s.buffer_ms, 0, 200);
}

void read_filter(Reader& r, const json& o, FilterSettings& s) {
    const std::string p = "filter";
    r.check_keys(o, p, {"taps", "phase", "phase_custom", "apodize", "double_double"});
    r.integer(o, "taps", p, s.taps, 16, 1 << 20);
    r.enumeration(o, "phase", p, s.phase, kPhase);
    r.number(o, "phase_custom", p, s.phase_custom, 0.0, 1.0);
    r.boolean(o, "apodize", p, s.apodize);
    r.boolean(o, "double_double", p, s.double_double);
}

void read_stage_bands(Reader& r, const json& o, const char* key, std::vector<StageBandSettings>& out, bool ch) {
    auto it = o.find(key);
    if (it == o.end()) return;
    const std::string p = std::string("stage.") + key;
    if (!it->is_array()) return r.error(p, "must be an array");
    out.clear();
    for (size_t i = 0; i < it->size(); ++i) {
        const std::string bp = p + "[" + std::to_string(i) + "]";
        const json& b = (*it)[i];
        if (!b.is_object()) {
            r.error(bp, "must be an object");
            continue;
        }
        if (ch) r.check_keys(b, bp, {"type", "f", "q", "gain_db", "ch"});
        else r.check_keys(b, bp, {"type", "f", "q", "gain_db"});
        StageBandSettings x;
        r.string(b, "type", bp, x.type);
        // NOTCH, BP, TILT, LPN / HPN (q: the slope in dB / octave): per-channel bands only
        const bool base = x.type == "PK" || x.type == "LSC" || x.type == "HSC" || x.type == "LP" || x.type == "HP";
        const bool more = x.type == "NOTCH" || x.type == "BP" || x.type == "TILT" || x.type == "LPN" || x.type == "HPN";
        if (!base && !(ch && more)) {
            r.error(bp + ".type", ch ? "must be one of \"PK\" \"LSC\" \"HSC\" \"LP\" \"HP\" \"NOTCH\" \"BP\" \"TILT\" \"LPN\" \"HPN\""
                                     : "must be one of \"PK\" \"LSC\" \"HSC\" \"LP\" \"HP\"");
            continue;
        }
        r.number(b, "f", bp, x.f, 1.0, 100000.0);
        if (x.type == "LPN" || x.type == "HPN") r.number(b, "q", bp, x.q, 6.0, 96.0);
        else r.number(b, "q", bp, x.q, 0.05, 40.0);
        r.number(b, "gain_db", bp, x.gain_db, -30.0, 30.0);
        if (ch) {
            r.string(b, "ch", bp, x.ch);
            if (x.ch != "L" && x.ch != "R" && x.ch != "LR" && x.ch != "M" && x.ch != "S") {
                r.error(bp + ".ch", "must be one of \"L\" \"R\" \"LR\" \"M\" \"S\"");
                continue;
            }
        }
        out.push_back(x);
    }
}

void read_stage(Reader& r, const json& o, StageSettings& s) {
    const std::string p = "stage";
    r.check_keys(o, p, {"lib", "bypass", "bands", "linear", "ir", "comp", "auto_preamp", "space"});
    r.string(o, "lib", p, s.lib);
    r.boolean(o, "bypass", p, s.bypass);
    read_stage_bands(r, o, "bands", s.bands, true);
    read_stage_bands(r, o, "linear", s.linear, false);
    r.boolean(o, "auto_preamp", p, s.auto_preamp);
    if (auto* sp = r.object(o, "space", p)) {
        const std::string sq = "stage.space";
        r.check_keys(*sp, sq, {"enabled", "hrtf", "angle", "room", "amount", "head", "timbre"});
        r.boolean(*sp, "enabled", sq, s.space);
        r.string(*sp, "hrtf", sq, s.hrtf_path);
        r.number(*sp, "angle", sq, s.space_angle, 10.0, 60.0);
        r.number(*sp, "room", sq, s.space_room, 0.0, 1.0);
        r.number(*sp, "amount", sq, s.space_amount, 0.0, 1.0);
        r.number(*sp, "head", sq, s.space_head, 0.8, 1.2);
        r.string(*sp, "timbre", sq, s.space_timbre);
        if (s.space_timbre != "original" && s.space_timbre != "speakers") r.error(sq + ".timbre", "must be original or speakers");
    }
    if (auto* ir = r.object(o, "ir", p)) {
        r.check_keys(*ir, "stage.ir", {"path", "gain_db"});
        r.string(*ir, "path", "stage.ir", s.ir_path);
        r.number(*ir, "gain_db", "stage.ir", s.ir_gain_db, -24.0, 12.0);
    }
    if (auto* c = r.object(o, "comp", p)) {
        const std::string cp = "stage.comp";
        r.check_keys(*c, cp, {"enabled", "lo", "hi", "attack_ms", "release_ms", "bands"});
        r.boolean(*c, "enabled", cp, s.comp);
        r.number(*c, "lo", cp, s.comp_lo, 40.0, 2000.0);
        r.number(*c, "hi", cp, s.comp_hi, 500.0, 16000.0);
        r.number(*c, "attack_ms", cp, s.comp_attack_ms, 0.1, 200.0);
        r.number(*c, "release_ms", cp, s.comp_release_ms, 5.0, 2000.0);
        auto it = c->find("bands");
        if (it != c->end()) {
            if (!it->is_array() || it->size() != 3) r.error(cp + ".bands", "must be an array of 3");
            else
                for (size_t i = 0; i < 3; ++i) {
                    const std::string bp = cp + ".bands[" + std::to_string(i) + "]";
                    const json& b = (*it)[i];
                    if (!b.is_object()) {
                        r.error(bp, "must be an object");
                        continue;
                    }
                    r.check_keys(b, bp, {"thr_db", "ratio", "makeup_db"});
                    r.number(b, "thr_db", bp, s.comp_thr_db[i], -60.0, 0.0);
                    r.number(b, "ratio", bp, s.comp_ratio[i], 1.0, 20.0);
                    r.number(b, "makeup_db", bp, s.comp_makeup_db[i], -12.0, 12.0);
                }
        }
    }
}

void read_eq(Reader& r, const json& o, EqSettings& s) {
    const std::string p = "eq";
    r.check_keys(o, p, {"enabled", "preamp_db", "bands"});
    r.boolean(o, "enabled", p, s.enabled);
    r.auto_or_number(o, "preamp_db", p, s.preamp_db, -60.0, 24.0);
    auto it = o.find("bands");
    if (it == o.end()) return;
    if (!it->is_array()) return r.error("eq.bands", "must be an array");
    s.bands.clear();
    for (size_t i = 0; i < it->size(); ++i) {
        const std::string bp = "eq.bands[" + std::to_string(i) + "]";
        const json& b = (*it)[i];
        if (!b.is_object()) {
            r.error(bp, "must be an object");
            continue;
        }
        r.check_keys(b, bp, {"type", "f", "q", "gain_db", "on"});
        EqBand band;
        r.enumeration(b, "type", bp, band.type, kEqType);
        r.number(b, "f", bp, band.f, 1.0, 100000.0);
        r.number(b, "q", bp, band.q, 0.01, 100.0);
        r.number(b, "gain_db", bp, band.gain_db, -30.0, 30.0);
        r.boolean(b, "on", bp, band.on);
        s.bands.push_back(band);
    }
}

json auto_or(const std::optional<double>& v) { return v ? json(*v) : json("auto"); }

}  // namespace

bool LoadResult::ok() const {
    return std::none_of(diagnostics.begin(), diagnostics.end(),
                        [](const Diagnostic& d) { return d.level == Diagnostic::Level::Error; });
}

LoadResult settings_from_json(const json& j) {
    LoadResult res;
    Reader r(res.diagnostics);
    if (!j.is_object()) {
        r.error("", "settings must be a JSON object");
        return res;
    }
    Settings& s = res.settings;
    r.check_keys(j, "", {"version", "output", "core", "filter", "eq", "crossfeed", "channel", "stage", "match", "volume", "headroom_db",
                         "dsd_modulator", "design"});
    int version = kSettingsVersion;
    r.integer(j, "version", "", version, 1, 1000);
    if (version > kSettingsVersion)
        r.warn("version", "newer than this build (" + std::to_string(kSettingsVersion) + "); unknown fields are ignored");
    s.version = kSettingsVersion;

    if (auto* o = r.object(j, "output", "")) read_output(r, *o, s.output);
    r.enumeration(j, "core", "", s.core, kCoreMode);
    if (auto* o = r.object(j, "filter", "")) read_filter(r, *o, s.filter);
    if (auto* o = r.object(j, "eq", "")) read_eq(r, *o, s.eq);
    if (auto* o = r.object(j, "crossfeed", "")) {
        r.check_keys(*o, "crossfeed", {"enabled", "fc", "amount", "model"});
        r.boolean(*o, "enabled", "crossfeed", s.crossfeed.enabled);
        r.number(*o, "fc", "crossfeed", s.crossfeed.fc, 100.0, 3000.0);
        r.number(*o, "amount", "crossfeed", s.crossfeed.amount, 0.0, 1.0);
        r.enumeration(*o, "model", "crossfeed", s.crossfeed.model, kCrossfeedModel);
    }
    if (auto* o = r.object(j, "channel", "")) {
        r.check_keys(*o, "channel", {"width", "mono", "swap", "balance", "invert", "delay_l_ms", "delay_r_ms", "limiter"});
        r.number(*o, "width", "channel", s.channel.width, 0.0, 2.0);
        r.boolean(*o, "mono", "channel", s.channel.mono);
        r.boolean(*o, "swap", "channel", s.channel.swap);
        r.number(*o, "balance", "channel", s.channel.balance, -1.0, 1.0);
        r.boolean(*o, "invert", "channel", s.channel.invert);
        r.number(*o, "delay_l_ms", "channel", s.channel.delay_l_ms, 0.0, 20.0);
        r.number(*o, "delay_r_ms", "channel", s.channel.delay_r_ms, 0.0, 20.0);
        r.boolean(*o, "limiter", "channel", s.channel.limiter);
    }
    if (auto* o = r.object(j, "stage", "")) read_stage(r, *o, s.stage);
    if (auto* o = r.object(j, "match", "")) {
        r.check_keys(*o, "match", {"measure", "compare"});
        r.boolean(*o, "measure", "match", s.match.measure);
        r.boolean(*o, "compare", "match", s.match.compare);
    }
    if (auto* o = r.object(j, "volume", "")) {
        r.check_keys(*o, "volume", {"mode", "db"});
        r.enumeration(*o, "mode", "volume", s.volume.mode, kVolumeMode);
        r.number(*o, "db", "volume", s.volume.db, -120.0, 0.0);
    }
    r.number(j, "headroom_db", "", s.headroom_db, -24.0, 24.0);
    if (auto* o = r.object(j, "dsd_modulator", "")) {
        r.check_keys(*o, "dsd_modulator", {"order", "osr"});
        r.integer(*o, "order", "dsd_modulator", s.modulator.order, 0, 0, {5, 8});
        r.integer(*o, "osr", "dsd_modulator", s.modulator.osr, 0, 0, {64, 128, 256, 512, 1024});
    }
    if (auto* o = r.object(j, "design", "")) {
        r.check_keys(*o, "design", {"threads", "cache_limit_mb"});
        r.integer(*o, "threads", "design", s.design.threads, 0, 256);
        r.integer(*o, "cache_limit_mb", "design", s.design.cache_limit_mb, 0, 1 << 20);
    }
    return res;
}

LoadResult settings_from_string(const std::string& text) {
    json j;
    try {
        j = json::parse(text);
    } catch (const json::exception& e) {   // a syntax error, or a number past double's range (1e400: out_of_range)
        LoadResult res;
        res.diagnostics.push_back({Diagnostic::Level::Error, "", std::string("JSON parse error: ") + e.what()});
        return res;
    }
    return settings_from_json(j);
}

namespace {
json stage_json(const StageSettings& p) {
    auto bands = [](const std::vector<StageBandSettings>& v, bool ch) {
        json a = json::array();
        for (const auto& b : v) {
            json x = {{"type", b.type}, {"f", b.f}, {"q", b.q}, {"gain_db", b.gain_db}};
            if (ch) x["ch"] = b.ch;
            a.push_back(x);
        }
        return a;
    };
    json cb = json::array();
    for (int i = 0; i < 3; ++i) cb.push_back({{"thr_db", p.comp_thr_db[i]}, {"ratio", p.comp_ratio[i]}, {"makeup_db", p.comp_makeup_db[i]}});
    return {{"lib", p.lib},
            {"bypass", p.bypass},
            {"bands", bands(p.bands, true)},
            {"linear", bands(p.linear, false)},
            {"ir", {{"path", p.ir_path}, {"gain_db", p.ir_gain_db}}},
            {"comp",
             {{"enabled", p.comp}, {"lo", p.comp_lo}, {"hi", p.comp_hi}, {"attack_ms", p.comp_attack_ms}, {"release_ms", p.comp_release_ms}, {"bands", cb}}},
            {"auto_preamp", p.auto_preamp},
            {"space",
             {{"enabled", p.space}, {"hrtf", p.hrtf_path}, {"angle", p.space_angle}, {"room", p.space_room}, {"amount", p.space_amount},
              {"head", p.space_head}, {"timbre", p.space_timbre}}}};
}
}  // namespace

json settings_to_json(const Settings& s) {
    json bands = json::array();
    for (const auto& b : s.eq.bands)
        bands.push_back({{"type", to_name(kEqType, b.type)}, {"f", b.f}, {"q", b.q}, {"gain_db", b.gain_db}, {"on", b.on}});
    return {
        {"version", kSettingsVersion},
        {"output",
         {{"api", to_name(kOutputApi, s.output.api)},
          {"device", s.output.device},
          {"rate", s.output.rate},
          {"dsd", to_name(kDsdMode, s.output.dsd)},
          {"dsd_pcm_lowpass", s.output.dsd_pcm_lowpass},
          {"dsd_pcm_limiter", s.output.dsd_pcm_limiter},
          {"max_dsd", s.output.max_dsd},
          {"dsd_lead_in_ms", s.output.dsd_lead_in_ms},
          {"buffer_ms", s.output.buffer_ms}}},
        {"core", to_name(kCoreMode, s.core)},
        {"filter",
         {{"taps", s.filter.taps},
          {"phase", to_name(kPhase, s.filter.phase)},
          {"phase_custom", s.filter.phase_custom},
          {"apodize", s.filter.apodize},
          {"double_double", s.filter.double_double}}},
        {"eq", {{"enabled", s.eq.enabled}, {"preamp_db", auto_or(s.eq.preamp_db)}, {"bands", bands}}},
        {"crossfeed", {{"enabled", s.crossfeed.enabled}, {"fc", s.crossfeed.fc}, {"amount", s.crossfeed.amount}, {"model", to_name(kCrossfeedModel, s.crossfeed.model)}}},
        {"channel",
         {{"width", s.channel.width},
          {"mono", s.channel.mono},
          {"swap", s.channel.swap},
          {"balance", s.channel.balance},
          {"invert", s.channel.invert},
          {"delay_l_ms", s.channel.delay_l_ms},
          {"delay_r_ms", s.channel.delay_r_ms},
          {"limiter", s.channel.limiter}}},
        {"stage", stage_json(s.stage)},
        {"match", {{"measure", s.match.measure}, {"compare", s.match.compare}}},
        {"volume", {{"mode", to_name(kVolumeMode, s.volume.mode)}, {"db", s.volume.db}}},
        {"headroom_db", s.headroom_db},
        {"dsd_modulator", {{"order", s.modulator.order}, {"osr", s.modulator.osr}}},
        {"design", {{"threads", s.design.threads}, {"cache_limit_mb", s.design.cache_limit_mb}}},
    };
}

int pcm_output_rate(int fs_in, const std::string& rate) {
    const long t = rate_value(rate);
    if (t == -3) return 2L * fs_in <= 1536000 ? 2 * fs_in : fs_in;   // 2x: twice the source rate, for every track
    if (t <= 0 && t != -1) return fs_in;                             // native (or invalid)
    const long cap = t == -1 ? (fs_in % 44100 == 0 ? 705600 : 768000) : t;
    if (2L * fs_in > cap) return fs_in;
    int ratio = 1;
    while (ratio < 32 && static_cast<long>(ratio) * 2 * fs_in <= cap) ratio *= 2;
    return ratio * fs_in;
}

int modulator_input_rate(int fs_in) { return pcm_output_rate(fs_in, "auto"); }

}  // namespace daphne

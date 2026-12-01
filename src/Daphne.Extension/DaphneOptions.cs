using System;
using System.Globalization;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.IO;
using Miku;
using Miku.Audio;

namespace DaphneMiku;

/// <summary>
/// Daphne's own settings (upsampler, filter, DSD modulator, filter design), kept with the module's settings in MIKU's
/// settings file. The page (web/daphne.js) applies its menus' limits; the core only checks ranges.
/// </summary>
public sealed class DaphneOptions
{
    public string Upsampler { get; set; } = "off";       // off | pcm | dsd
    public string Target { get; set; } = "native";       // upsampler pcm: native | 2x | max | fixed
    public int? FixedRate { get; set; }                  // target fixed: Hz (null: MIKU's 固定取樣率)
    public int Taps { get; set; } = 2048;
    public string Phase { get; set; } = "intermediate";  // linear | intermediate | minimum | custom
    public double PhaseCustom { get; set; } = 0.5;       // phase custom: 0 (linear) .. 1 (minimum)
    public bool Apodize { get; set; }
    public bool DoubleDouble { get; set; }               // double-double convolution
    public int Order { get; set; } = 8;                  // DSD modulator: 5 | 8
    public int Osr { get; set; } = 128;                  // DSD64 .. DSD1024
    public int DsdPcmLowpass { get; set; } = 24;         // DSD → PCM low-pass, kHz: 24 | 30 | 50
    public bool DsdPcmLimiter { get; set; } = true;      // DSD → PCM: limiter instead of clipping above full scale
    public int Threads { get; set; }                     // filter design threads, 0 = automatic
    public int CacheLimitMb { get; set; } = 1024;        // filter cache limit: 500 | 1024 | 2048 MB

    public JsonObject ToJson() => new()
    {
        ["upsampler"] = Upsampler, ["target"] = Target, ["fixedRate"] = FixedRate, ["taps"] = Taps, ["phase"] = Phase,
        ["phaseCustom"] = PhaseCustom, ["apodize"] = Apodize, ["doubleDouble"] = DoubleDouble, ["order"] = Order, ["osr"] = Osr,
        ["dsdPcmLowpass"] = DsdPcmLowpass, ["dsdPcmLimiter"] = DsdPcmLimiter, ["threads"] = Threads, ["cacheLimitMb"] = CacheLimitMb,
    };

    public void Load(JsonElement o) => Merge(o);

    public void Merge(JsonElement o)
    {
        foreach (var p in o.EnumerateObject())
        {
            var v = p.Value;
            switch (p.Name)
            {
                case "upsampler": Upsampler = v.GetString() is "pcm" or "dsd" ? v.GetString() : "off"; break;
                case "target": Target = v.GetString() is "2x" or "max" or "fixed" ? v.GetString() : "native"; break;
                case "fixedRate": FixedRate = v.ValueKind == JsonValueKind.Number ? v.GetInt32() : null; break;
                case "taps": Taps = Math.Clamp(v.GetInt32(), 16, 1 << 20); break;
                case "phase": Phase = v.GetString() is "linear" or "minimum" or "custom" ? v.GetString() : "intermediate"; break;
                case "phaseCustom": PhaseCustom = Math.Clamp(v.GetDouble(), 0, 1); break;
                case "apodize": Apodize = v.GetBoolean(); break;
                case "doubleDouble": DoubleDouble = v.GetBoolean(); break;
                case "order": Order = v.GetInt32() == 5 ? 5 : 8; break;
                case "osr": Osr = v.GetInt32() is 64 or 128 or 256 or 512 or 1024 ? v.GetInt32() : 128; break;
                case "dsdPcmLowpass": DsdPcmLowpass = v.GetInt32() is 30 or 50 ? v.GetInt32() : 24; break;
                case "dsdPcmLimiter": DsdPcmLimiter = v.GetBoolean(); break;
                case "threads": Threads = Math.Clamp(v.GetInt32(), 0, 256); break;
                case "cacheLimitMb": CacheLimitMb = v.GetInt32() is 500 or 1024 or 2048 ? v.GetInt32() : 1024; break;
            }
        }
    }
}

/// <summary>MIKU's settings + Daphne's options → Daphne's settings JSON (core/include/daphne/engine/settings.h) for one track.</summary>
static class SettingsMap
{
    /// <summary>
    /// The upsampler in effect: shared mode never upsamples (Windows' mixer converts everything), and neither does YouTube
    /// Music (a live source): upsampled on ASIO at 352.8 / 384 kHz it left the player hanging in the driver (2026-10-29).
    /// </summary>
    public static string Upsampler(Settings s, DaphneOptions o, Track t) => s.OutputMode == "shared" || t?.IsLive == true ? "off" : o.Upsampler;

    /// <summary>output.rate: the target of the PCM upsampler; the source rate otherwise.</summary>
    static string Rate(Settings s, DaphneOptions o, Track t)
    {
        if (Upsampler(s, o, t) != "pcm") return "native";
        return o.Target switch
        {
            "2x" => "2x",   // twice each track's own rate (gapless across sample rates)
            "max" => "auto",
            "fixed" => (o.FixedRate ?? s.FixedRate).ToString(CultureInfo.InvariantCulture),
            _ => "native",
        };
    }

    /// <summary>
    /// ReplayGain for Daphne's gain stage: the tag's gain plus the preamp, raised only as far as the tag's peak allows.
    /// Without a peak tag the gain only lowers the level. DSD sent directly has no gain stage.
    /// </summary>
    public static double ReplayGainDb(Settings s, Track t) => t == null || t.IsDsd ? 0 : s.ReplayGainDb(t) ?? 0;

    public static string Build(Settings s, DaphneOptions o, Track t, bool hardwareVolume)
    {
        var j = new JsonObject();
        string api = s.OutputMode switch { "asio" => "asio", "shared" => "wasapi_shared", _ => "wasapi_exclusive" };
        string device = s.OutputMode == "asio" ? s.AsioDriver ?? "" : s.DeviceId ?? "";
        string dsd = s.DsdFor(s.OutputMode) switch { "dop" => "dop", "pcm" => "pcm", _ => "auto" };   // native: ASIO native, else DoP
        j["output"] = new JsonObject
        {
            ["api"] = api, ["device"] = device, ["rate"] = Rate(s, o, t), ["dsd"] = dsd,
            ["dsd_pcm_lowpass"] = o.DsdPcmLowpass, ["dsd_pcm_limiter"] = o.DsdPcmLimiter,
            ["max_dsd"] = s.DsdLimit(),   // MIKU's DAC 最高 DSD
            ["buffer_ms"] = Math.Clamp(s.BufferMs, 40, 200),   // MIKU's 緩衝大小, 40 .. 200 ms (WASAPI; ASIO: the driver's)
        };
        j["core"] = Upsampler(s, o, t) == "dsd" ? "dsd" : "pcm";
        j["filter"] = new JsonObject
        {
            ["taps"] = o.Taps, ["phase"] = o.Phase, ["phase_custom"] = o.PhaseCustom,
            // apodizing belongs to the upsampling filter (the PCM upsampler or the DSD pre-filter; off with the upsampler off)
            ["apodize"] = o.Apodize && Upsampler(s, o, t) != "off",
            ["double_double"] = o.DoubleDouble,
        };

        // MIKU's DSP: EQ (with loudness as two more shelves), crossfeed and the channel tools run in Daphne
        var d = s.Dsp;
        // Compare: MIKU's "hold to hear the original": the processing off for the moment (the stage in bypass, its
        // settings kept so nothing is rebuilt), the original played at the processed sound's loudness (Daphne's "match")
        bool cmp = d != null && d.Enabled && d.Compare;
        bool dsp = d != null && d.Enabled && !cmp;
        var bands = new JsonArray();
        void Band(string t, double fc, double gain, double q0, bool on)
        {
            string type = t switch { "LSC" or "LS" => "LS", "HSC" or "HS" => "HS", "LP" => "LP", "HP" => "HP", _ => "PK" };
            double q = type is "LS" or "HS" ? ShelfSlope(q0, gain) : q0;
            bands.Add(new JsonObject { ["type"] = type, ["f"] = fc, ["q"] = Math.Clamp(q, 0.05, 30), ["gain_db"] = gain, ["on"] = on });
        }
        // an installed module's DSP stage (MIKU.Extensibility IDspStageProvider: MIKU Pro DSP) runs here from its library,
        // after the channel tools and before the limiter, as in MIKU's own cores; with its linear-phase EQ it takes
        // MIKU's EQ bands (the loudness shelves stay in Daphne's EQ)
        var sp = DspProcessor.StageProvider;
        string lib = sp?.NativeLibrary;
        bool staged = !string.IsNullOrEmpty(lib) && File.Exists(lib);
        bool eqToStage = staged && sp.TakesHostEq;
        var linear = new JsonArray();
        if ((dsp || cmp) && d.EqOn)
            foreach (var b in d.Bands)
            {
                if (!eqToStage) { if (dsp) Band(b.Type, b.Fc, b.Gain, b.Q, b.On); }
                else if (b.On && ((b.Type ?? "PK").ToUpperInvariant() is "LP" or "LPQ" or "HP" or "HPQ" || Math.Abs(b.Gain) >= 1e-6))
                    linear.Add(StageBand(b.Type, b.Fc, b.Gain, b.Q, null));
            }
        // loudness: MIKU's own shelves (Dsp.cs LoudnessBands): up to +8 dB at 100 Hz and +4 dB at 10 kHz
        double ls = Math.Clamp(d?.Loudness ?? 50, 0, 100) / 100;
        if (dsp && d.LoudnessOn && ls > 0) { Band("LSC", 100, 8 * ls, 0.7, true); Band("HSC", 10000, 4 * ls, 0.7, true); }
        var eq = new JsonObject { ["enabled"] = dsp && bands.Count > 0, ["bands"] = bands };
        eq["preamp_db"] = dsp && !d.AutoPreamp ? JsonValue.Create(Math.Min(0, d.PreampDb)) : JsonValue.Create("auto");
        j["eq"] = eq;
        // MIKU's crossfeed feed (direct vs crossfed level in dB) → the mix amount k: k / (1 - k) = 10^(-feed / 20)
        double r = Math.Pow(10, -(d?.Crossfeed?.Feed ?? 4.5) / 20);
        j["crossfeed"] = new JsonObject
        {
            ["enabled"] = dsp && d.Crossfeed.On, ["fc"] = Math.Clamp(d?.Crossfeed?.Fc ?? 700, 100, 3000), ["amount"] = Math.Clamp(r / (1 + r), 0, 1),
            ["model"] = "bs2b",   // Bauer's, as MIKU's own cores: the direct sound a shelf that keeps a centred sound's highs
        };
        // mono / width, swap, balance, polarity, delay per channel, limiter (Daphne's channel stage)
        j["channel"] = new JsonObject
        {
            ["width"] = dsp ? Math.Clamp(d.Width / 100, 0, 2) : 1.0, ["mono"] = dsp && d.Mono, ["swap"] = dsp && d.Swap,
            ["balance"] = dsp ? Math.Clamp(d.Balance, -1, 1) : 0.0, ["invert"] = dsp && d.Invert,
            ["delay_l_ms"] = dsp ? Math.Clamp(d.DelayL, 0, 20) : 0.0, ["delay_r_ms"] = dsp ? Math.Clamp(d.DelayR, 0, 20) : 0.0,
            ["limiter"] = dsp && d.Limiter,
        };

        if (staged) j["stage"] = Stage(lib, sp.NativeSettings, linear, dsp);
        j["match"] = new JsonObject { ["measure"] = dsp, ["compare"] = cmp };

        // volume: digital in the core (also on ASIO); hardware volume is set on the endpoint by the extension (fixed here)
        bool digital = s.VolumeMode == "digital" && !hardwareVolume;
        double db = s.Muted ? -120 : Math.Clamp(s.VolumeDb, -120, 0);
        j["volume"] = new JsonObject { ["mode"] = digital ? "digital" : "fixed", ["db"] = digital ? db : 0 };
        j["headroom_db"] = Math.Clamp(ReplayGainDb(s, t), -24, 24);
        j["dsd_modulator"] = new JsonObject { ["order"] = o.Order, ["osr"] = o.Osr };
        j["design"] = new JsonObject { ["threads"] = o.Threads, ["cache_limit_mb"] = o.CacheLimitMb };
        return j.ToJsonString();
    }

    /// <summary>slope: a per-channel LP / HP's dB per octave; other than 12 it goes as LPN / HPN with the slope for q.</summary>
    static JsonObject StageBand(string type, double fc, double gain, double q, string ch, double slope = 12)
    {
        string t = (type ?? "PK").ToUpperInvariant() switch
        {
            "LS" or "LSC" => "LSC", "HS" or "HSC" => "HSC", "LP" or "LPQ" => "LP", "HP" or "HPQ" => "HP",
            "NOTCH" when ch != null => "NOTCH", "BP" when ch != null => "BP", "TILT" when ch != null => "TILT", _ => "PK",
        };
        double qq = Math.Clamp(q <= 0 ? 0.707 : q, 0.05, 40);
        if (ch != null && t is "LP" or "HP" && slope != 12) { t += "N"; qq = Math.Clamp(Math.Round(slope / 6) * 6, 6, 96); }
        var b = new JsonObject
        {
            ["type"] = t, ["f"] = Math.Clamp(fc, 1, 100000), ["q"] = qq, ["gain_db"] = Math.Clamp(gain, -30, 30),
        };
        if (ch != null) b["ch"] = ch;
        return b;
    }

    /// <summary>The module's settings (its NativeSettings: MIKU Pro DSP's JSON) as Daphne's "stage"; bypass while MIKU's DSP is off.</summary>
    static JsonObject Stage(string lib, string settings, JsonArray linear, bool dsp)
    {
        JsonNode m = null;
        try { m = JsonNode.Parse(string.IsNullOrEmpty(settings) ? "{}" : settings); } catch (JsonException) { }
        static double Num(JsonNode n, string key, double def) => n?[key] is JsonValue v && v.TryGetValue(out double x) && double.IsFinite(x) ? x : def;
        static bool Flag(JsonNode n, string key, bool def) => n?[key] is JsonValue v && v.TryGetValue(out bool x) ? x : def;
        static string Text(JsonNode n, string key) => n?[key] is JsonValue v && v.TryGetValue(out string x) ? x : "";
        bool on = Flag(m, "on", true);
        var bands = new JsonArray();
        if (on && Flag(m, "bandsOn", true) && m?["bands"] is JsonArray list)
            foreach (var b in list)
            {
                string ch = Text(b, "ch").ToUpperInvariant(), type = Text(b, "type").ToUpperInvariant();
                double gain = Num(b, "gain", 0);
                if (!Flag(b, "on", true) || ch is not ("L" or "R" or "LR" or "M" or "S") || (gain == 0 && type is not ("LP" or "HP" or "NOTCH" or "BP"))) continue;
                bands.Add(StageBand(type, Num(b, "fc", 1000), gain, Num(b, "q", 0.707), ch, Num(b, "slope", 12)));
            }
        var ir = m?["ir"]; var comp = m?["comp"];
        var cb = new JsonArray();
        for (int i = 0; i < 3; i++)
        {
            var b = comp?["bands"] is JsonArray a && i < a.Count ? a[i] : null;
            cb.Add(new JsonObject { ["thr_db"] = Math.Clamp(Num(b, "threshold", -24), -60, 0), ["ratio"] = Math.Clamp(Num(b, "ratio", 2), 1, 20), ["makeup_db"] = Math.Clamp(Num(b, "makeup", 0), -12, 12) });
        }
        return new JsonObject
        {
            ["lib"] = lib, ["bypass"] = !dsp,
            ["bands"] = bands, ["linear"] = on ? linear : new JsonArray(),
            ["ir"] = new JsonObject { ["path"] = on && Flag(ir, "on", false) ? Text(ir, "path") : "", ["gain_db"] = Math.Clamp(Num(ir, "gain", 0), -24, 12) },
            ["comp"] = new JsonObject
            {
                ["enabled"] = on && Flag(comp, "on", false), ["lo"] = Math.Clamp(Num(comp, "lo", 200), 40, 2000), ["hi"] = Math.Clamp(Num(comp, "hi", 3000), 500, 16000),
                ["attack_ms"] = Math.Clamp(Num(comp, "attack", 10), 0.1, 200), ["release_ms"] = Math.Clamp(Num(comp, "release", 150), 5, 2000), ["bands"] = cb,
            },
            ["auto_preamp"] = Flag(m, "autoPreamp", true),
            ["space"] = Space(m?["space"], on),
        };
    }

    /// <summary>The module's virtual speakers as the stage's "space" (the module resolves the head's file into space.path).</summary>
    static JsonObject Space(JsonNode sp, bool on)
    {
        static double Num(JsonNode n, string key, double def) => n?[key] is JsonValue v && v.TryGetValue(out double x) && double.IsFinite(x) ? x : def;
        static string Text(JsonNode n, string key) => n?[key] is JsonValue v && v.TryGetValue(out string x) ? x : "";
        bool en = on && sp?["on"] is JsonValue o && o.TryGetValue(out bool b) && b;
        string path = en ? Text(sp, "path") : "";
        return new JsonObject
        {
            ["enabled"] = en && path.Length > 0, ["hrtf"] = path,
            ["angle"] = Math.Clamp(Num(sp, "angle", 30), 10, 60), ["room"] = Math.Clamp(Num(sp, "room", 0.3), 0, 1),
            ["amount"] = Math.Clamp(Num(sp, "amount", 0.4), 0, 1), ["head"] = Math.Clamp(Num(sp, "size", 1), 0.8, 1.2),
            ["timbre"] = Text(sp, "timbre") == "speakers" ? "speakers" : "original",
        };
    }

    /// <summary>MIKU's shelf Q → the RBJ shelf slope S that Daphne's LS / HS take (1/Q² = (A + 1/A)(1/S − 1) + 2).</summary>
    static double ShelfSlope(double q, double gainDb)
    {
        double a = Math.Pow(10, gainDb / 40), k = a + 1 / a;
        double s = 1 / ((1 / (q * q) - 2) / k + 1);
        return double.IsFinite(s) && s > 0 ? Math.Min(s, 1.0) : 1.0;
    }
}

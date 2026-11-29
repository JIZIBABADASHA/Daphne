using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using NAudio.CoreAudioApi;
using Miku;
using Miku.Audio;

namespace DaphneMiku;

/// <summary>
/// The Daphne playback core for MIKU (DaphneExtension: IAudioCoreProvider): daphne_core.dll (C++) plays the file
/// itself — decoding, the processing chain (resampling filter, DSD modulator), WASAPI / ASIO output, DSD (native /
/// DoP / → PCM), gapless.
///
/// MIKU features on this core:
///   • output mode / device / ASIO driver → Daphne's output; DSD 播放方式 → output.dsd (native = ASIO native DSD, else DoP)
///   • DAC 最高 DSD → output.max_dsd; 緩衝大小 → output.buffer_ms (the WASAPI device buffer)
///   • digital volume, EQ, crossfeed → Daphne (changes glide in place)
///   • hardware volume → the WASAPI endpoint volume (also for DSD sent directly, like the MIKU core)
///   • ReplayGain → Daphne's gain stage (raised only as far as the peak tag allows)
///   • YouTube Music → the core's live input (MIKU's shared ring, path "live:"): the page's audio goes through the same
///     chain (upsampling, EQ, crossfeed, the final quantizer) to the same output
///   • not available on this core: balance, invert
/// </summary>
public sealed partial class DaphneEngine : IAudioEngine
{
    readonly Settings _s;
    readonly DaphneOptions _opts;
    readonly SemaphoreSlim _gate = new(1, 1);
    IntPtr _p;
    Thread _poll;
    volatile bool _disposed;

    // The core's calls that change what plays never run on MIKU's thread: dc_stop / dc_apply wait for a load in
    // progress or a driver that is slow to let go (MIKU froze on a track change while the Audiobyte driver hung).
    // A stop bumps _epoch and runs dc_stop in the background (it cancels a load in progress: DC_ERR_CANCELLED); a load
    // first waits for the stops before it, and is not taken as playing when a stop came while it ran.
    // A load also cancels the one before it (dc_cancel): a track change during a long first design does not wait for
    // the design of the track left; a load that a later one or a stop replaced while it waited is skipped.
    long _epoch, _loadSeq;
    readonly object _nativeLock = new();
    Task _stopping = Task.CompletedTask, _loading = Task.CompletedTask, _applying = Task.CompletedTask;
    // The calls made on the caller's thread (pause, seek, the meter, the next track, the state): MIKU makes them while
    // a core switch disposes this engine on another thread. Dispose frees the player only when none is left in it.
    int _direct;

    Track _track, _next;
    Track _wanted;   // the track the last LoadAsync asked for (ReconfigureAsync loads it again), with its seek and play
    double _wantedSeek;
    bool _wantedPlay;
    double _pausedAt;
    volatile bool _loaded, _playing;
    double _position, _duration;
    double? _liveLatency;   // YouTube Music: seconds from the page to the DAC (the core's live stats)
    SignalInfo _signal;
    JsonElement _report;
    List<int> _asioRates;
    string _asioDriver;
    DateTime _diagAt;
    static readonly Dictionary<string, List<int>> s_asioRates = new(StringComparer.OrdinalIgnoreCase);
    DeviceCaps _caps;
    MMDevice _hwDevice;
    double? _hwRestoreDb;
    string _hwDeviceId;

    public Func<Track> PeekNext { get; set; }
    public Func<Task> ReleaseOthers { get; set; }
    public event Action<Track> TrackStarted;
    public event Action Ended;
    public event Action<string> Failed;
    public event Action Changed;
    public event Action<Track> Loading;

    readonly Miku.Extensibility.IExtensionHost _host;
    string _designText;
    bool _designing;
    DateTime _designPostAt;

    public DaphneEngine(Settings settings, Action<Action> ui, DaphneOptions options, Miku.Extensibility.IExtensionHost host = null)
    {
        _s = settings;
        _opts = options;
        _host = host;
        _p = DaphneNative.dc_create();
        _poll = new Thread(PollLoop) { IsBackground = true, Name = "daphne poll" };
        _poll.Start();
    }

    // ───────────────────────────── state ─────────────────────────────

    public SignalInfo Signal => _signal;
    public bool LastFailureWasDevice { get; private set; }
    public Track Track => _track;
    public bool IsPlaying => _loaded && _playing;
    public bool IsLoaded => _loaded;
    public DeviceCaps Caps => _caps;
    public double Position => _loaded ? _position : _pausedAt;
    /// <summary>YouTube Music: what the page wrote and the core has not played yet (the ring, the chain and its ring, the device).</summary>
    public double? LiveLatency => _track?.IsLive == true && _loaded ? _liveLatency : null;
    /// <summary>
    /// FileBytes waits for the rest of a file still being copied here (MIKU's 遠端音樂庫: its whole size is in
    /// &lt;file&gt;.growing until it is complete), so MIKU can start a song of another computer before it has all of it.
    /// DSD files are read without FileBytes: MIKU copies those whole first.
    /// </summary>
    public bool ReadsGrowingFiles => true;

    /// <summary>Daphne's events and state, every 50 ms: gapless switches, the end, failures, position.</summary>
    void PollLoop()
    {
        while (!_disposed)
        {
            try
            {
                if (_p != IntPtr.Zero)
                {
                    // events and the design progress never wait for a load in progress (a first design can take minutes)
                    string ev;
                    while ((ev = DaphneNative.PollEvent(_p)) != null) OnEvent(ev);
                    PostDesign(DaphneNative.dc_design(_p));
                }
                if (_p != IntPtr.Zero && _loaded)
                {
                    var st = DaphneNative.State(_p);
                    if (st != null)
                    {
                        using var doc = JsonDocument.Parse(st);
                        var r = doc.RootElement;
                        _position = r.GetProperty("position").GetDouble();
                        _duration = r.GetProperty("duration").GetDouble();
                        _report = r.GetProperty("report").Clone();
                        if (r.TryGetProperty("live", out var lv))
                        {
                            DaphneNative.dc_live_rate(LiveBus.SourceRate);   // the page reports its rate once it runs
                            double fill = lv.GetProperty("fill").GetDouble();
                            double lat = _report.TryGetProperty("latency_ms", out var lm) ? lm.GetDouble() / 1000 : 0;
                            _liveLatency = Math.Max(0, fill + lv.GetProperty("read").GetDouble() - _position + lat);
                            LiveBus.Fill = fill;
                        }
                        else _liveLatency = null;
                        if (r.TryGetProperty("asio_rates", out var ar) && ar.GetArrayLength() > 0)
                        {
                            var list = ar.EnumerateArray().Select(x => x.GetInt32()).ToList();
                            _asioRates = list;
                            if (_asioDriver != null) lock (s_asioRates) s_asioRates[_asioDriver] = list;
                        }
                        // diagnostics in MIKU's log every 2 s while playing
                        if (_playing && DateTime.UtcNow - _diagAt > TimeSpan.FromSeconds(2) && r.TryGetProperty("debug", out var dbg))
                        {
                            _diagAt = DateTime.UtcNow;
                            Log.Info($"[daphne] pos {_position:0.00} state {r.GetProperty("state").GetString()} {dbg.GetRawText()}");
                        }
                    }
                }
            }
            catch (Exception ex) { Log.Error("daphne poll", ex); }
            Thread.Sleep(50);
        }
    }

    void OnEvent(string json)
    {
        using var doc = JsonDocument.Parse(json);
        var e = doc.RootElement;
        switch (e.GetProperty("type").GetString())
        {
            case "track":
            {
                // gapless: the next track is heard now
                var t = _next;
                _next = null;
                if (t == null) break;
                _track = t;
                RefreshReport();
                _signal = BuildSignal();
                TrackStarted?.Invoke(t);
                QueueNext();
                Changed?.Invoke();
                break;
            }
            case "ended":
                _loaded = false;
                _playing = false;
                _pausedAt = 0;
                Ended?.Invoke();
                Changed?.Invoke();
                break;
            case "failed":
            {
                string m = e.TryGetProperty("error", out var x) ? x.GetString() : "playback failed";
                Log.Info("[daphne] " + m);
                _loaded = false;
                _playing = false;
                Failed?.Invoke("Daphne 內核：" + ReadableError(m));
                Changed?.Invoke();
                break;
            }
            case "started":
            case "changed":
                // playback (re)started, or a new filter / processing chain is playing: the signal path follows
                RefreshReport();
                _signal = BuildSignal();
                Changed?.Invoke();
                break;
            case "info":
                if (e.TryGetProperty("text", out var tx))
                {
                    string text = tx.GetString();
                    Log.Info("[daphne] " + text);
                    if (text.StartsWith("designing")) _designText = text;
                    string n = Notice(text);
                    if (n != null) _host?.Post("notice", new { text = n });   // web/daphne.js shows it as a toast
                }
                break;
        }
    }

    /// <summary>
    /// A filter is being designed (first load, or a rebuild in the background): the page shows a progress popup
    /// (web/daphne.js, event "design").
    /// </summary>
    void PostDesign(double f)
    {
        if (_host == null) return;
        bool active = f < 1.0;
        if (active)
        {
            if (!_designing || DateTime.UtcNow - _designPostAt > TimeSpan.FromMilliseconds(200))
            {
                _designing = true;
                _designPostAt = DateTime.UtcNow;
                _host.Post("design", new { progress = f, text = Describe(_designText), done = false });
            }
        }
        else if (_designing)
        {
            _designing = false;
            _host.Post("design", new { progress = 1.0, text = Describe(_designText), done = true });
            _designText = null;   // the next popup names its own design, never this one
        }
    }

    /// <summary>The core's "designing ..." message in the page's words.</summary>
    static string Describe(string t)
    {
        if (string.IsNullOrEmpty(t)) return "設計濾波器";
        var m = System.Text.RegularExpressions.Regex.Match(t, @"designing the filter for (\d+) -> (\d+) Hz");
        if (m.Success) return $"{int.Parse(m.Groups[1].Value) / 1000.0:0.#} → {int.Parse(m.Groups[2].Value) / 1000.0:0.#} kHz 濾波器";
        m = System.Text.RegularExpressions.Regex.Match(t, @"designing (.+?) in the background");
        return m.Success ? m.Groups[1].Value : "設計濾波器";
    }

    void RefreshReport()
    {
        if (!EnterDirect()) return;
        string st;
        try { st = DaphneNative.State(_p); }
        finally { LeaveDirect(); }
        if (st == null) return;
        using var doc = JsonDocument.Parse(st);
        _report = doc.RootElement.GetProperty("report").Clone();
        _duration = doc.RootElement.GetProperty("duration").GetDouble();
    }

    // ───────────────────────────── transport ─────────────────────────────

    bool UseHardwareVolume(bool dsdDirect) =>
        _s.OutputMode != "asio" && (_s.VolumeMode == "hardware" || (dsdDirect && _s.VolumeMode == "digital"));

    string SettingsFor(Track t) => SettingsMap.Build(_s, _opts, t, UseHardwareVolume(false) && _s.VolumeMode == "hardware");

    public async Task LoadAsync(Track t, double seek, bool play)
    {
        LastFailureWasDevice = false;
        if (t == null) return;
        long mine = Interlocked.Increment(ref _loadSeq);
        long epoch = Interlocked.Read(ref _epoch);   // a stop from here on: this load does not play
        _wanted = t; _wantedSeek = seek; _wantedPlay = play;
        Loading?.Invoke(t);
        if (t.IsLive)
        {
            if (!LiveBus.Ready)
            {
                // this load took its number but cannot start: what came before (a load in its design, a track) stops
                // here as for a stop, or it would start with nobody to pause, seek or meter it (it sees a later number)
                Interlocked.Increment(ref _epoch);
                _ = StopNative();
                _loaded = false;
                _playing = false;
                _track = t;
                Failed?.Invoke("YouTube Music 的聲音還沒有接上（頁面尚未載入完成）。");
                return;
            }
            // the core reads the page's audio from MIKU's shared ring; a live track has no position to start from
            DaphneNative.dc_live_bus(LiveBus.Ptr, LiveBus.CapFrames, LiveBus.SourceRate);
            seek = 0;
        }
        else if (play && ReleaseOthers != null)
        {
            try { await Task.WhenAny(ReleaseOthers(), Task.Delay(1500)); } catch (Exception ex) { Log.Error("ReleaseOthers", ex); }
        }
        await EnterReplacing(mine);
        try
        {
            if (Replaced(mine, epoch)) return;   // a later track or a stop came while this load waited
            _track = t;
            _next = null;
            _pausedAt = seek;
            _loaded = false;
            _asioDriver = _s.OutputMode == "asio" ? _s.AsioDriver : null;
            ProbeCaps();
            string json = SettingsFor(t);
            string path = t.IsLive ? "live:" : t.Path;
            await StopsBefore();   // a stop issued before this load must not cancel it
            string err = null;
            Task<int> load;
            lock (_nativeLock)
                _loading = load = Task.Run(() => Replaced(mine, epoch) || _disposed ? DaphneNative.ErrCancelled : DaphneNative.Load(_p, path, json, seek, play, out err));
            int r = await load;
            if (epoch != Interlocked.Read(ref _epoch))
            {
                // stopped while it loaded: dc_stop cancelled it (DC_ERR_CANCELLED) or stops it now; not playing
                if (r == DaphneNative.Ok) _ = StopNative();
                return;
            }
            // a later track came while it loaded: cancelled (dc_cancel), or started just before; the later load stops it
            if (mine != Interlocked.Read(ref _loadSeq)) return;
            if (r != DaphneNative.Ok) { Fail(r, err); return; }
            _loaded = true;
            _playing = play;
            _position = seek;
            RefreshReport();
            _signal = BuildSignal();
            ApplyHardwareVolume();
            QueueNext();
        }
        finally { _gate.Release(); Changed?.Invoke(); }
    }

    bool Replaced(long mine, long epoch) => mine != Interlocked.Read(ref _loadSeq) || epoch != Interlocked.Read(ref _epoch);

    /// <summary>
    /// Waits for the gate while the load holding it (an earlier track) is cancelled. Repeated every 50 ms while this
    /// is the latest load: the earlier one may not have reached dc_load yet, where a cancel takes effect. dc_cancel
    /// returns at once (it sets a flag) and only touches a load in progress, which can only be the earlier one while
    /// this one waits; it is called here, not queued, so it never lands after this load has entered.
    /// </summary>
    async Task EnterReplacing(long mine)
    {
        var enter = _gate.WaitAsync();
        while (!enter.IsCompleted && !_disposed)
        {
            if (mine == Interlocked.Read(ref _loadSeq) && EnterDirect())
                try { DaphneNative.dc_cancel(_p); }
                finally { LeaveDirect(); }
            await Task.WhenAny(enter, Task.Delay(50));
        }
        await enter;
    }

    // The core's messages are English (they go to the log as they are); the common ones are shown to the user in
    // MIKU's language, as what happened and what to do about it (MIKU's toast has no button: the place to fix it is
    // named in the text); anything else as it came. The same table as miku/engine.js, with WASAPI's HRESULTs.
    const string Out = "設定 → 音訊 → 輸出裝置";
    static string KhzText(string hz) =>
        (double.Parse(hz, System.Globalization.CultureInfo.InvariantCulture) / 1000.0).ToString("0.#", System.Globalization.CultureInfo.InvariantCulture) + " kHz";
    static string Named(Match m, string fallback) => m.Groups[1].Success && m.Groups[1].Value.Length > 0 ? $"「{m.Groups[1].Value}」" : fallback;
    static string FirstNumber(Match m)
    {
        for (int i = 1; i < m.Groups.Count; i++)
            if (m.Groups[i].Success) return m.Groups[i].Value;
        return null;
    }
    static readonly (Regex re, Func<Match, string> text)[] Readable =
    {
        (new Regex(@"cannot open (FLAC|WAV/AIFF|MP3) file|FFmpeg: (cannot open file|no stream info|no audio stream)|not a DSF or DFF file|file too short"),
            _ => "檔案損毀，或不是支援的音訊格式"),
        (new Regex(@"cannot map (\d+) source channels to (\d+)"), m => $"裝置有 {m.Groups[2].Value} 個聲道，無法播放 {m.Groups[1].Value} 聲道的檔案"),
        // the device is busy, or will not be held
        (new Regex(@"(.+?) is in exclusive use by another application|HRESULT 0x8889000A"),
            m => $"{Named(m, "輸出裝置")}正被另一個程式獨佔（例如其他播放器或通話軟體）。請關閉那個程式後再按播放，或到 {Out} 改選其他裝置。"),
        (new Regex(@"could not take (.+?) in exclusive \(hog\) mode"),
            m => $"無法獨佔{Named(m, "輸出裝置")}，可能有其他程式正在使用它。請關閉其他會發出聲音的程式後再按播放，或到 設定 → 音訊 把輸出模式改為共享。"),
        (new Regex(@"(.+?) does not offer exclusive \(hog\) mode|HRESULT 0x8889000E"),
            m => $"{Named(m, "這個裝置")}不允許獨佔模式。請到 設定 → 音訊 把輸出模式改為共享，或到 {Out} 改選其他裝置。"),
        // not there
        (new Regex(@"Core Audio device not found|wasapi: device not found|ASIO driver not found|HRESULT 0x88890004|HRESULT 0x80070490"),
            _ => $"找不到選擇的輸出裝置，可能已拔除、關機或進入休眠。請重新連接後再按播放，或到 {Out} 改選其他裝置。"),
        (new Regex(@"no system output device|no Core Audio output device"), _ => "系統目前沒有可用的輸出裝置。請連接喇叭、耳機或 DAC 後再按播放。"),
        (new Regex(@"no ASIO drivers installed|this build has no ASIO support"),
            _ => "找不到 ASIO 驅動程式。請安裝 DAC 廠商的 ASIO 驅動，或到 設定 → 音訊 把輸出模式改為 WASAPI。"),
        (new Regex(@"another ASIO stream is open"), _ => "ASIO 驅動程式正被另一個串流使用。請關閉其他使用 ASIO 的程式後再按播放。"),
        (new Regex(@"cannot load ASIO driver (.+)|ASIO init failed"),
            m => $"無法載入 ASIO 驅動程式{(m.Groups[1].Success ? $"「{m.Groups[1].Value}」" : "")}。請確認 DAC 已連接並開機，或重新安裝驅動程式。"),
        (new Regex(@"(.+?) has no output (?:streams|channels)|driver reports 0 physical output channels"),
            m => $"{Named(m, "這個裝置")}沒有輸出聲道，不能用來播放。請到 {Out} 改選其他裝置。"),
        // the rate or the DSD format
        (new Regex(@"locked (\d+) Hz, not the DSD(\d+) rate"),
            m => $"輸出裝置不支援 DSD{m.Groups[2].Value}（DoP），只能以 {KhzText(m.Groups[1].Value)} 播放。請到 設定 → 音訊 把「升頻」改為 PCM，或改選支援 DSD 的 DAC。"),
        (new Regex(@"DSD output \(dsd core\) needs"), _ => "「轉成 DSD」需要獨佔模式。請到 設定 → 音訊 把輸出模式改為獨佔，或把「升頻」改為 PCM。"),
        (new Regex(@"output\.dsd = native needs"), _ => "這個輸出不支援原生 DSD。請到 設定 → 音訊 把「DSD 播放方式」改為 DoP 或 PCM。"),
        (new Regex(@"DoP needs a 24- or 32-bit integer"), _ => "輸出裝置不支援 DoP（需要 24 位元以上的整數格式）。請到 設定 → 音訊 把「DSD 播放方式」改為 PCM。"),
        (new Regex(@"is above output\.max_dsd"), _ => "這個 DSD 檔案的取樣率高於「DAC 最高 DSD 取樣倍率」，請到 設定 → 音訊 調整這個設定。"),
        (new Regex(@"not an integer multiple of the source rate (\d+)"),
            m => $"輸出裝置不支援 {KhzText(m.Groups[1].Value)} 這一系列的取樣率。請到 {Out} 改選其他裝置，或改用共享模式由系統轉換。"),
        (new Regex(@"instead of (\d+) Hz|cannot lock (\d+) Hz|failed to lock (\d+) Hz|HRESULT 0x88890008"),
            m => { string r = FirstNumber(m); return $"輸出裝置不支援{(r != null ? $" {KhzText(r)} " : "這個")}取樣率。請到 設定 → 音訊 把「升頻」調低或關閉，或到 {Out} 改選其他裝置。"; }),
        // there, but it does not start (after the specific causes above)
        (new Regex(@"could not (?:start|create the IO procedure for|restart the IO stream for) (.+)|ASIO start failed|(?:Start|Initialize|Activate IAudioClient) failed \(HRESULT"),
            m => $"{Named(m, "輸出裝置")}無法開始播放，可能正在休眠或被其他程式佔用。請喚醒或重新連接裝置後再按播放，或到 {Out} 改選其他裝置。"),
    };

    // The core's step down to what the device takes (DSD -> PCM, DSD128 -> DSD64): told once per device and session
    // (the core sends the "output fallback:" line once). The same as miku/engine.js.
    static readonly (Regex re, Func<Match, string> text)[] Notices =
    {
        (new Regex(@"^output fallback: (.+) does not play DSD \(DoP\): playing PCM at (\d+) Hz"),
            m => $"「{m.Groups[1].Value}」不支援 DSD（DoP），這次改用 PCM {KhzText(m.Groups[2].Value)} 播放。設定不變；換成支援 DSD 的 DAC 就會照原設定播放。"),
        (new Regex(@"^output fallback: (.+) does not play DSD(\d+) \(DoP\): DSD(\d+) instead"),
            m => $"「{m.Groups[1].Value}」不支援 DSD{m.Groups[2].Value}，已改用 DSD{m.Groups[3].Value} 播放。"),
    };

    static string Notice(string text)
    {
        foreach (var n in Notices)
        {
            var m = n.re.Match(text ?? "");
            if (m.Success) return n.text(m);
        }
        return null;
    }

    static string ReadableError(string err)
    {
        string s = err ?? "";
        foreach (var r in Readable)
        {
            var m = r.re.Match(s);
            if (m.Success) return r.text(m);
        }
        return s;
    }

    int Fail(int code, string err)
    {
        if (code == DaphneNative.ErrCancelled)   // stopped while it loaded: nothing to report
        {
            Log.Info("[daphne] load cancelled (stop)");
            return code;
        }
        LastFailureWasDevice = code == DaphneNative.ErrDevice;
        _signal = null;
        Log.Info($"[daphne] load failed ({code}): {err}");
        Failed?.Invoke(code == DaphneNative.ErrDevice ? "Daphne 內核無法開啟輸出裝置：" + ReadableError(err) : "Daphne 內核無法播放：" + ReadableError(err));
        return code;
    }

    /// <summary>Gapless: tell the core what follows (it continues without a gap when the format matches).</summary>
    void QueueNext()
    {
        // MIKU is asked for the next track first, outside the count: PeekNext takes the player's lock and may check a CD
        // or a remote track, and Dispose should wait only for the calls into the core
        var n = _loaded && _s.Gapless && _track?.IsLive != true ? PeekNext?.Invoke() : null;
        if (!EnterDirect()) return;
        try { QueueNextIn(n); }
        finally { LeaveDirect(); }
    }

    void QueueNextIn(Track n)
    {
        if (!_loaded || !_s.Gapless || _track?.IsLive == true) { DaphneNative.dc_set_next(_p, null); return; }   // a live stream has no end
        if (n == null || n.IsLive || n.Codec == "CD" || string.IsNullOrEmpty(n.Path)) { _next = null; DaphneNative.dc_set_next(_p, null); return; }
        _next = n;
        // its own ReplayGain goes with it: in track mode a gapless album gets each track's gain at the boundary
        DaphneNative.dc_set_next_gain(_p, n.Path, SettingsMap.ReplayGainDb(_s, n));
    }

    public void Pause()
    {
        if (_loaded && EnterDirect())
            try { DaphneNative.dc_pause(_p, 1); }
            finally { LeaveDirect(); }
        _playing = false;
        _pausedAt = Position;
        Changed?.Invoke();
    }

    public void Resume()
    {
        if (_loaded)
        {
            if (!EnterDirect()) return;   // Dispose has begun: nothing resumed, so the state stays as it is
            try { DaphneNative.dc_pause(_p, 0); }
            finally { LeaveDirect(); }
            _playing = true; Changed?.Invoke(); return;
        }
        var t = _track;
        if (t != null) _ = LoadAsync(t, _pausedAt, true);
    }

    public Task SeekAsync(double pos)
    {
        if (_track?.IsLive == true) return Task.CompletedTask;   // YouTube Music seeks in its own page
        if (!_loaded) { _pausedAt = pos; return Task.CompletedTask; }
        if (!EnterDirect()) return Task.CompletedTask;
        try { DaphneNative.dc_seek(_p, pos); }
        finally { LeaveDirect(); }
        _position = pos;
        Changed?.Invoke();
        return Task.CompletedTask;
    }

    /// <summary>
    /// dc_stop in the background (never on MIKU's thread); a load in progress is cancelled by it. Once disposing, only
    /// Dispose's own stop (last) runs: a later one (a load that ended after it) would run on the player being freed.
    /// </summary>
    Task StopNative(bool last = false)
    {
        var p = _p;
        lock (_nativeLock)
        {
            var before = _stopping;
            _stopping = Task.Run(async () =>
            {
                await before;
                try { if (p != IntPtr.Zero && (last || !_disposed)) DaphneNative.dc_stop(p); }
                catch (Exception ex) { Log.Error("daphne stop", ex); }
            });
            return _stopping;
        }
    }

    Task StopsBefore() { lock (_nativeLock) return _stopping; }

    public void Stop()
    {
        Interlocked.Increment(ref _epoch);
        _ = StopNative();
        _loaded = false;
        _playing = false;
        _track = null; _next = null; _signal = null; _pausedAt = 0; _wanted = null;
        RestoreHardwareVolume();
        Changed?.Invoke();
    }

    /// <summary>
    /// The output changed: the track asked for last is loaded again. Not the one loaded now: a track change at the same
    /// moment would be undone. No stop of its own first (dc_load stops what plays): a stop would also skip that change,
    /// which waits at the gate with the epoch from before it.
    /// </summary>
    public async Task ReconfigureAsync()
    {
        var t = _wanted;
        if (t == null) return;
        bool pending = !ReferenceEquals(t, _track);   // asked for, not yet taken by its load
        await LoadAsync(t, pending ? _wantedSeek : Position, pending ? _wantedPlay : IsPlaying);
    }

    /// <summary>Daphne's own settings changed (the page): the core applies them in place / rebuilds / restarts the device.</summary>
    public Task ApplyOptionsAsync()
    {
        if (_loaded && _track != null) Apply();
        return Task.CompletedTask;
    }

    void Apply()
    {
        if (!_loaded || _track == null) return;
        // in the background, in order: dc_apply waits for a load or a stop in progress
        string json = SettingsFor(_track);
        var p = _p;
        lock (_nativeLock)
        {
            var before = _applying;
            _applying = Task.Run(async () =>
            {
                await before;
                if (p == IntPtr.Zero || _disposed) return;
                int r = DaphneNative.Apply(p, json, out var err);
                if (r != DaphneNative.Ok) Log.Info("[daphne] settings: " + err);
            });
        }
    }

    public void InvalidateNext() => QueueNext();

    /// <summary>
    /// PCM rates of the ASIO driver this core has open (the core probes them while opening it), so MIKU's settings page
    /// doesn't open the driver a second time: ASIO drivers often allow one client, and a second open stops this core's stream.
    /// </summary>
    public List<int> AsioRates(string driver)
    {
        if (_s.OutputMode != "asio" || driver == null) return null;
        bool mine = string.Equals(driver, _asioDriver ?? _s.AsioDriver, StringComparison.OrdinalIgnoreCase);
        if (!mine) return null;
        if (_asioRates != null) return _asioRates;
        lock (s_asioRates) if (s_asioRates.TryGetValue(driver, out var cached)) return cached;
        // open in DSD mode (no PCM list): never let the page open the driver while we stream on it
        return _loaded ? new List<int> { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000 } : null;
    }

    // ───────────────────────────── volume & dsp ─────────────────────────────

    bool DsdDirect => _report.ValueKind == JsonValueKind.Object && _report.GetProperty("source").GetProperty("dsd_rate").GetInt32() > 0 &&
                      (_report.GetProperty("filter").GetString() ?? "").Contains("DSD file sent directly");

    public void ApplyVolume()
    {
        Apply();
        ApplyHardwareVolume();
        if (_loaded) _signal = BuildSignal();
    }

    public void ApplyDsp()
    {
        Apply();
        if (_loaded) _signal = BuildSignal();
        Changed?.Invoke();
    }

    void ProbeCaps()
    {
        if (_s.OutputMode == "asio") { _caps = null; _hwDeviceId = null; return; }
        try { using var d = Devices.Open(_s.DeviceId); _hwDeviceId = d.ID; _caps = Devices.Probe(d); }
        catch { _caps = null; _hwDeviceId = null; }
    }

    /// <summary>Hardware volume: the hardware mode, or the digital mode while DSD is sent directly (no digital volume on DSD).</summary>
    void ApplyHardwareVolume()
    {
        bool dsd = DsdDirect;
        bool hw = _s.OutputMode != "asio" && (_s.VolumeMode == "hardware" || (dsd && _s.VolumeMode == "digital"));
        if (!hw || _hwDeviceId == null) { if (!dsd) RestoreHardwareVolume(); return; }
        try
        {
            _hwDevice ??= Devices.Open(_hwDeviceId);
            var v = _hwDevice.AudioEndpointVolume;
            if (dsd && _s.VolumeMode == "digital" && _hwRestoreDb == null) _hwRestoreDb = v.MasterVolumeLevel;
            v.MasterVolumeLevel = (float)Math.Clamp(_s.VolumeDb, v.VolumeRange.MinDecibels, v.VolumeRange.MaxDecibels);
            v.Mute = _s.Muted;
        }
        catch (Exception ex) { Log.Error("daphne HW volume", ex); }
    }

    void RestoreHardwareVolume()
    {
        if (_hwRestoreDb == null || _hwDevice == null) return;
        try { var v = _hwDevice.AudioEndpointVolume; v.MasterVolumeLevel = (float)_hwRestoreDb.Value; v.Mute = false; } catch { }
        _hwRestoreDb = null;
    }

    public (double l, double r, long clips, long underruns) Meter()
    {
        if (!_loaded || !EnterDirect()) return (0, 0, 0, 0);
        double l, r;
        try { DaphneNative.dc_meter(_p, out l, out r); }
        finally { LeaveDirect(); }
        long u = _report.ValueKind == JsonValueKind.Object ? _report.GetProperty("underruns").GetInt64() : 0;
        long c = _report.ValueKind == JsonValueKind.Object ? _report.GetProperty("clipped").GetInt64() : 0;
        return (l, r, c, u);
    }

    // ───────────────────────────── signal path ─────────────────────────────

    /// <summary>The loaded track's PCM rate (DSD files: after conversion) and the device rate, for the settings page; null when nothing is loaded.</summary>
    /// <summary>YouTube Music is the track (playing or loading): Daphne does not upsample it (SettingsMap.Upsampler).</summary>
    public bool LiveTrack => (_track ?? _wanted)?.IsLive == true;

    public object NowPlaying()
    {
        if (!_loaded || _report.ValueKind != JsonValueKind.Object) return null;
        try
        {
            var src = _report.GetProperty("source");
            var dev = _report.GetProperty("device");
            // dsd: the DSD rate of a DSD file sent directly (0 when it is converted to PCM)
            return new { source = src.GetProperty("rate").GetInt32(), dsd = DsdDirect ? src.GetProperty("dsd_rate").GetInt32() : 0, device = dev.GetProperty("rate").GetInt32() };
        }
        catch (Exception) { return null; }
    }

    SignalInfo BuildSignal()
    {
        var t = _track;
        if (t == null || _report.ValueKind != JsonValueKind.Object) return null;
        var src = _report.GetProperty("source");
        var dev = _report.GetProperty("device");
        string filter = _report.GetProperty("filter").GetString() ?? "";
        var chain = _report.GetProperty("chain").EnumerateArray().Select(x => x.GetString()).ToList();
        int dsdRate = src.GetProperty("dsd_rate").GetInt32();
        bool isDsd = dsdRate > 0 || t.IsDsd;
        string devType = dev.GetProperty("type").GetString() ?? "";
        bool nativeDsd = devType.StartsWith("DSD");
        bool dop = filter.Contains("DoP");
        bool dsdOut = nativeDsd || dop;
        int devRate = dev.GetProperty("rate").GetInt32();
        // the core's output rate; WASAPI shared may convert it to the mixer's rate (system_rate) after that
        int sysRate = _report.TryGetProperty("system_rate", out var sr) && sr.ValueKind == JsonValueKind.Number ? sr.GetInt32() : 0;
        // the device took none of the track's rates (ASIO): the core resampled the track itself; the card shows the file's rate
        int resFrom = src.TryGetProperty("resampled_from", out var rf) && rf.ValueKind == JsonValueKind.Number ? rf.GetInt32() : 0;
        int srcRate = dsdRate > 0 ? dsdRate : resFrom > 0 ? resFrom : src.GetProperty("rate").GetInt32();
        // WASAPI exclusive at a rate the DAC cannot lock: the track went through the Windows mixer instead
        bool viaMixer = _s.OutputMode != "shared" && _s.OutputMode != "asio" && sysRate > 0;
        string mode = _s.OutputMode switch { "asio" => "ASIO", "shared" => "WASAPI 共享", _ => viaMixer ? "WASAPI 共享（自動）" : "WASAPI 獨佔" };
        // a DSD file sent as DSD: the core's own word for it. A DSD file converted to PCM may still leave as DSD again
        // (the DSD modulator), which is processed (and PCM → DSD keeps the core's digital volume)
        bool sentDirect = isDsd && filter.StartsWith("none (DSD file sent directly)");
        bool dsdFile = sentDirect;
        // DSP: what changes the sound (MIKU's EQ, crossfeed); the volume and ReplayGain have their own rows
        var dsp = chain.Where(x => x is "eq" or "crossfeed").Select(x => x == "eq" ? "EQ" : "Crossfeed").ToList();
        double rg = SettingsMap.ReplayGainDb(_s, t);
        string format = nativeDsd ? "DSD 原生" : FormatText(devType, dev.GetProperty("bits").GetInt32(), dev.GetProperty("container").GetInt32());
        string volumeMode = dsdFile && _s.VolumeMode == "digital" ? (_caps != null && _caps.HardwareVolume ? "hardware" : "none") : _s.VolumeMode;
        var info = new SignalInfo
        {
            Codec = t.Codec,
            SourceRate = srcRate,
            SourceBits = isDsd ? 1 : t.Bits,
            Dsd = isDsd,
            DsdLabel = isDsd && srcRate > 0 ? "DSD" + (srcRate / (srcRate % 44100 == 0 ? 44100 : 48000)) : null,
            Lossy = t.IsLossy,
            Dop = dop,
            DsdDirect = dsdOut,
            DsdTransport = nativeDsd ? "Native" : dop ? "Dop" : null,
            Resampled = isDsd ? !sentDirect : dsdOut || devRate != srcRate || sysRate > 0 || resFrom > 0,   // DSD → PCM (→ DSD), PCM → DSD, another rate
            OutputRate = sysRate > 0 ? sysRate : devRate,
            OutputFormat = format,
            OutputBits = nativeDsd ? 1 : dev.GetProperty("bits").GetInt32(),
            Mode = mode,
            Device = _report.GetProperty("device_name").GetString(),
            DspActive = dsp.Count > 0,
            DspSummary = dsp.Count > 0 ? string.Join(" · ", dsp) : null,
            ReplayGainDb = Math.Abs(rg) > 1e-9 ? rg : null,
            Decoder = t.IsLive ? "WebView 音訊" : "Daphne",
            SourceChannels = src.GetProperty("channels").GetInt32(),
            VolumeMode = volumeMode,
        };
        // warnings under the card
        var notes = new List<string>();
        if (_s.Dsp != null && _s.Dsp.Enabled && (Math.Abs(_s.Dsp.Balance) > 0.001 || _s.Dsp.Invert))
            notes.Add("Daphne 內核沒有平衡 / 反相，這兩項設定不會作用。");
        if (resFrom > 0)
            notes.Add($"DAC 不支援 {Khz(resFrom)} kHz，這首改以 {Khz(src.GetProperty("rate").GetInt32())} kHz 播放（Daphne 重新取樣，非 bit-perfect）。");
        if (viaMixer)
            notes.Add($"DAC 無法以獨佔模式鎖定 {Khz(devRate)} kHz，這首改經 Windows 混音器轉成 {Khz(sysRate)} kHz 播放（非 bit-perfect）。");
        else if (sysRate > 0)
            notes.Add($"裝置目前是 {Khz(sysRate)} kHz，由 Windows 把 {Khz(devRate)} kHz 轉成裝置的取樣率。");
        if (dsdFile && volumeMode == "none")
            notes.Add("DSD 直送時無法使用數位音量，DAC 會以原始音量輸出，請用 DAC 的音量旋鈕調整。");
        long clipped = _report.TryGetProperty("clipped", out var cl) ? cl.GetInt64() : 0;
        if (clipped > 0) notes.Add($"已有 {clipped:N0} 個樣本超過滿刻度被削波；請調低數位音量或 EQ 前級。");
        info.Note = notes.Count > 0 ? string.Join("\n", notes) : null;
        info.Custom = BuildPath(t, src, dev, chain, isDsd, sentDirect, nativeDsd, dop, srcRate, devRate, mode, format, volumeMode, rg, notes);
        info.Quality = Quality(info, _report.GetProperty("bit_perfect").GetBoolean(), sentDirect);
        return info;
    }

    /// <summary>The device sample format the way MIKU writes it (24-bit, 24-bit（32-bit 容器）, 32-bit 浮點).</summary>
    static string FormatText(string type, int bits, int container) =>
        type.StartsWith("float") ? container + "-bit 浮點" : bits != container ? $"{bits}-bit（{container}-bit 容器）" : $"{bits}-bit";

    string Quality(SignalInfo i, bool bitPerfect, bool sentDirect)
    {
        if (i.Lossy) return "low";
        if (i.Mode == "WASAPI 共享") return "high";
        if (i.DsdDirect) return sentDirect ? "bitperfect" : "enhanced";   // a DSD file sent as DSD; DSD → PCM → DSD, PCM → DSD are processed
        return bitPerfect ? "bitperfect" : "enhanced";
    }

    public void RefreshSignal()
    {
        if (_loaded) _signal = BuildSignal();
    }

    /// <summary>
    /// A direct call may enter the player: not once Dispose has begun (it waits for those in it before dc_destroy).
    /// The count goes up (Interlocked: a full fence) before _disposed is read, and Dispose sets _disposed before a full
    /// fence (Interlocked.MemoryBarrier) and only then reads the count: a call either sees _disposed or is counted.
    /// </summary>
    bool EnterDirect()
    {
        Interlocked.Increment(ref _direct);
        if (!_disposed && _p != IntPtr.Zero) return true;
        Interlocked.Decrement(ref _direct);
        return false;
    }

    void LeaveDirect() => Interlocked.Decrement(ref _direct);

    public void Dispose()
    {
        _disposed = true;
        // pairs with EnterDirect's Interlocked.Increment: a direct call either sees _disposed or is counted. Its own line:
        // not left to the _epoch increment below, which a later change could move or drop
        Interlocked.MemoryBarrier();
        Interlocked.Increment(ref _epoch);
        var stop = StopNative(last: true);   // cancels a load in progress
        RestoreHardwareVolume();
        _hwDevice?.Dispose();
        _hwDevice = null;
        // dc_destroy only when no call is left on the player (the poll thread, a load, a stop, a settings change, a
        // direct call): freeing it under one would use freed memory. A driver that hangs keeps a call in it: then the
        // player is left as it is rather than freed under that call. At exit nothing is lost; on a core switch MIKU goes
        // on and that small handle stays until it quits. The device is let go either way once our dc_stop has returned
        // (it ends the core's player, which holds the device); only a dc_stop stuck in its driver keeps it.
        // One deadline for the three waits (7 s, as before the direct calls were waited for), each of them checked, so
        // the log says which one was still running.
        bool idle = false, pollDone = false, tasksDone = false, directDone = false;
        try
        {
            long deadline = Environment.TickCount64 + 7000;
            int Left() => (int)Math.Max(0, deadline - Environment.TickCount64);
            pollDone = _poll == null || _poll.Join(Left());
            Task[] calls;
            lock (_nativeLock) calls = new[] { stop, _loading, _applying };
            tasksDone = Task.WaitAll(calls, Left());
            directDone = SpinWait.SpinUntil(() => Volatile.Read(ref _direct) == 0, Left());
            idle = pollDone && tasksDone && directDone;
        }
        catch (Exception ex) { Log.Error("daphne dispose", ex); }
        if (!idle)
        {
            Log.Info($"[daphne] a call is still in the core (a driver not letting go): the player is not freed " +
                     $"(poll {(pollDone ? "done" : "running")}, load / stop / settings {(tasksDone ? "done" : "running")}, " +
                     $"direct calls left {Volatile.Read(ref _direct)})");
            return;
        }
        if (_p != IntPtr.Zero) { DaphneNative.dc_destroy(_p); _p = IntPtr.Zero; }
    }
}

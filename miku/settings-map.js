'use strict';
// Daphne's own settings (upsampler, filter, DSD modulator, filter design), kept with the module's settings in MIKU's
// settings file, and MIKU's settings + those → Daphne's settings JSON (core/include/daphne/engine/settings.h) for
// one track. The macOS side of src/Daphne.Extension/DaphneOptions.cs; the page (web/daphne.js) applies its menus'
// limits, the core only checks ranges.

const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));
const int = (v, d) => (Number.isFinite(+v) ? Math.round(+v) : d);

class DaphneOptions {
  constructor() {
    this.upsampler = 'off';        // off | pcm | dsd
    this.target = 'native';        // upsampler pcm: native | 2x | max | fixed
    this.fixedRate = null;         // target fixed: Hz (null: MIKU's 固定取樣率)
    this.taps = 2048;
    this.phase = 'intermediate';   // linear | intermediate | minimum | custom
    this.phaseCustom = 0.5;        // phase custom: 0 (linear) .. 1 (minimum)
    this.apodize = false;
    this.doubleDouble = false;     // double-double convolution
    this.order = 8;                // DSD modulator: 5 | 8
    this.osr = 128;                // DSD64 .. DSD1024
    this.dsdPcmLowpass = 24;       // DSD → PCM low-pass, kHz: 24 | 30 | 50
    this.dsdPcmLimiter = true;     // DSD → PCM: limiter instead of clipping above full scale
    this.threads = 0;              // filter design threads, 0 = automatic
    this.cacheLimitMb = 1024;      // filter cache limit: 500 | 1024 | 2048 MB
  }

  toJson() {
    const { upsampler, target, fixedRate, taps, phase, phaseCustom, apodize, doubleDouble, order, osr, dsdPcmLowpass, dsdPcmLimiter, threads, cacheLimitMb } = this;
    return { upsampler, target, fixedRate, taps, phase, phaseCustom, apodize, doubleDouble, order, osr, dsdPcmLowpass, dsdPcmLimiter, threads, cacheLimitMb };
  }

  merge(o) {
    if (!o || typeof o !== 'object') return;
    for (const [k, v] of Object.entries(o)) {
      switch (k) {
        case 'upsampler': this.upsampler = v === 'pcm' || v === 'dsd' ? v : 'off'; break;
        case 'target': this.target = ['2x', 'max', 'fixed'].includes(v) ? v : 'native'; break;
        case 'fixedRate': this.fixedRate = Number.isFinite(+v) && v !== null ? int(v, null) : null; break;
        case 'taps': this.taps = clamp(int(v, 2048), 16, 1 << 20); break;
        case 'phase': this.phase = ['linear', 'minimum', 'custom'].includes(v) ? v : 'intermediate'; break;
        case 'phaseCustom': this.phaseCustom = clamp(Number.isFinite(+v) ? +v : 0.5, 0, 1); break;
        case 'apodize': this.apodize = !!v; break;
        case 'doubleDouble': this.doubleDouble = !!v; break;
        case 'order': this.order = +v === 5 ? 5 : 8; break;
        case 'osr': this.osr = [64, 128, 256, 512, 1024].includes(+v) ? +v : 128; break;
        case 'dsdPcmLowpass': this.dsdPcmLowpass = [30, 50].includes(+v) ? +v : 24; break;
        case 'dsdPcmLimiter': this.dsdPcmLimiter = !!v; break;
        case 'threads': this.threads = clamp(int(v, 0), 0, 256); break;
        case 'cacheLimitMb': this.cacheLimitMb = [500, 1024, 2048].includes(+v) ? +v : 1024; break;
      }
    }
  }
}

const exclusive = s => s.outputMode === 'coreaudio-exclusive';

/** The upsampler in effect: shared mode never upsamples (the system mixer converts everything to its rate). */
const upsamplerOf = (s, o) => (exclusive(s) ? o.upsampler : 'off');

/** output.rate: the target of the PCM upsampler; the source rate otherwise. */
function rateOf(s, o) {
  if (upsamplerOf(s, o) !== 'pcm') return 'native';
  switch (o.target) {
    case '2x': return '2x';   // twice each track's own rate (gapless across sample rates)
    case 'max': return 'auto';
    case 'fixed': return String(o.fixedRate || s.fixedRate || 192000);
    default: return 'native';
  }
}

/**
 * ReplayGain for Daphne's gain stage: MIKU's own rule (the tag's gain plus the preamp, raised only as far as the
 * peak allows). DSD sent directly has no gain stage.
 */
function replayGainDb(host, s, t) {
  if (!t || (host.isDsd && host.isDsd(t))) return 0;
  const db = host.replayGainDb ? host.replayGainDb(t) : null;
  return Number.isFinite(db) ? db : 0;
}

/** MIKU's shelf Q → the RBJ shelf slope S that Daphne's LS / HS take (1/Q² = (A + 1/A)(1/S − 1) + 2). */
function shelfSlope(q, gainDb) {
  const a = Math.pow(10, gainDb / 40), k = a + 1 / a;
  const s = 1 / ((1 / (q * q) - 2) / k + 1);
  return Number.isFinite(s) && s > 0 ? Math.min(s, 1) : 1;
}

const bandType = t => ({ LSC: 'LS', HSC: 'HS', LP: 'LP', LPQ: 'LP', HP: 'HP', HPQ: 'HP' })[String(t || 'PK').toUpperCase()] || 'PK';

/** MIKU's volume mode on the Mac: there is no DAC hardware volume, "hardware" plays as digital (as MIKU's own core). */
const volumeModeOf = s => (s.volumeMode === 'fixed' ? 'fixed' : 'digital');

// a band as Daphne's stage takes it (ch: L, R, LR, M or S; none for the linear-phase ones). A steeper LP / HP (slope other
// than 12 dB / octave) is LPN / HPN with the slope for q.
function stageBand(b, ch) {
  const t = String(b.type || 'PK').toUpperCase();
  let type = t === 'LS' || t === 'LSC' ? 'LSC' : t === 'HS' || t === 'HSC' ? 'HSC' : t === 'LP' || t === 'LPQ' ? 'LP' : t === 'HP' || t === 'HPQ' ? 'HP'
    : ['NOTCH', 'BP', 'TILT'].includes(t) ? t : 'PK';
  let q = clamp(+b.q > 0 ? +b.q : 0.707, 0.05, 40);
  const slope = +b.slope;
  if (ch && (type === 'LP' || type === 'HP') && slope && slope !== 12) { type += 'N'; q = clamp(Math.round(slope / 6) * 6, 6, 96); }
  const x = { type, f: clamp(+b.fc || 1000, 1, 100000), q, gain_db: clamp(+b.gain || 0, -30, 30) };
  if (ch) x.ch = ch;
  return x;
}

// the module's settings (MIKU Pro DSP's) as Daphne's "stage"; bypass while MIKU's DSP is off
function stageOf(st, linear, dsp) {
  const m = st.settings || {}, on = m.on !== false, ir = m.ir || {}, comp = m.comp || {}, cb = Array.isArray(comp.bands) ? comp.bands : [];
  const num = (v, def) => (typeof v === 'number' && Number.isFinite(v) ? v : def);
  const bands = on ? (m.bands || []).filter(b => b && b.on !== false && m.bandsOn !== false && ['L', 'R', 'LR', 'M', 'S'].includes(b.ch) && (num(b.gain, 0) !== 0 || ['LP', 'HP', 'NOTCH', 'BP'].includes(b.type)))
    .map(b => stageBand(b, b.ch)) : [];
  return {
    lib: st.lib, bypass: !dsp, bands, linear: on ? linear : [],
    ir: { path: on && ir.on && typeof ir.path === 'string' ? ir.path : '', gain_db: clamp(num(ir.gain, 0), -24, 12) },
    comp: {
      enabled: on && !!comp.on, lo: clamp(num(comp.lo, 200), 40, 2000), hi: clamp(num(comp.hi, 3000), 500, 16000),
      attack_ms: clamp(num(comp.attack, 10), 0.1, 200), release_ms: clamp(num(comp.release, 150), 5, 2000),
      bands: [0, 1, 2].map(i => { const b = cb[i] || {}; return { thr_db: clamp(num(b.threshold, -24), -60, 0), ratio: clamp(num(b.ratio, 2), 1, 20), makeup_db: clamp(num(b.makeup, 0), -12, 12) }; }),
    },
    auto_preamp: m.autoPreamp !== false,
    space: (() => {   // the virtual speakers (the module resolves the head's file into space.path)
      const sp = m.space || {};
      return {
        enabled: on && !!sp.on && typeof sp.path === 'string' && sp.path !== '', hrtf: on && sp.on && typeof sp.path === 'string' ? sp.path : '',
        angle: clamp(num(sp.angle, 30), 10, 60), room: clamp(num(sp.room, 0.3), 0, 1), amount: clamp(num(sp.amount, 0.4), 0, 1),
        head: clamp(num(sp.size, 1), 0.8, 1.2), timbre: sp.timbre === 'speakers' ? 'speakers' : 'original',
      };
    })(),
  };
}

function build(host, s, o, t) {
  const j = {};
  const dsd = exclusive(s) && (s.dsdMode === 'dop' || s.dop === true) ? 'dop' : 'pcm';   // the Mac has no native DSD
  j.output = {
    api: exclusive(s) ? 'coreaudio_exclusive' : 'coreaudio_shared',
    device: s.deviceId || '',
    rate: rateOf(s, o),
    dsd,
    dsd_pcm_lowpass: o.dsdPcmLowpass,
    dsd_pcm_limiter: o.dsdPcmLimiter,
    max_dsd: [64, 128, 256, 512].includes(s.maxDsd) ? s.maxDsd : 0,   // MIKU's DAC 最高 DSD
    buffer_ms: clamp(int(s.bufferMs, 100), 40, 200),                  // MIKU's 緩衝大小 (the HAL's IO buffer)
  };
  j.core = upsamplerOf(s, o) === 'dsd' ? 'dsd' : 'pcm';
  j.filter = {
    taps: o.taps, phase: o.phase, phase_custom: o.phaseCustom,
    // apodizing belongs to the upsampling filter (the PCM upsampler or the DSD pre-filter; off with the upsampler off)
    apodize: o.apodize && upsamplerOf(s, o) !== 'off',
    double_double: o.doubleDouble,
  };

  // MIKU's DSP: EQ (with loudness as two more shelves), crossfeed and the channel tools run in Daphne
  const d = s.dsp || {};
  // compare: MIKU's "hold to hear the original": the processing off for the moment (the stage in bypass, its settings
  // kept so nothing is rebuilt), the original played at the processed sound's loudness (Daphne's "match")
  const cmp = !!(d.enabled && d.compare);
  const dsp = !!d.enabled && !cmp;
  const bands = [];
  const band = b => {
    const type = bandType(b.type);
    const q = type === 'LS' || type === 'HS' ? shelfSlope(+b.q || 0.707, +b.gain || 0) : +b.q || 0.707;
    bands.push({ type, f: +b.fc || 1000, q: clamp(q, 0.05, 30), gain_db: +b.gain || 0, on: b.on !== false });
  };
  // an installed module's DSP stage (MIKU Pro DSP; MIKU's host.dspStage: { lib, settings, takesEq }) runs here from its
  // library, after the channel tools and before the limiter, as in MIKU's own cores; with its linear-phase EQ it takes
  // MIKU's EQ bands (the loudness shelves stay in Daphne's EQ)
  const st = host.dspStage || null;
  const staged = !!(st && st.lib), eqToStage = staged && !!st.takesEq, linear = [];
  const isLpHp = t => ['LP', 'LPQ', 'HP', 'HPQ'].includes(String(t || 'PK').toUpperCase());
  if ((dsp || cmp) && d.eqOn)
    for (const b of d.bands || []) {
      if (!eqToStage) { if (dsp) band(b); }
      else if (b.on !== false && (isLpHp(b.type) || Math.abs(+b.gain || 0) >= 1e-6)) linear.push(stageBand(b));
    }
  // loudness: MIKU's own shelves (Dsp.cs LoudnessBands): up to +8 dB at 100 Hz and +4 dB at 10 kHz
  const ls = clamp(Number.isFinite(+d.loudness) ? +d.loudness : 50, 0, 100) / 100;
  if (dsp && d.loudnessOn && ls > 0) { band({ type: 'LSC', fc: 100, gain: 8 * ls, q: 0.7 }); band({ type: 'HSC', fc: 10000, gain: 4 * ls, q: 0.7 }); }
  j.eq = { enabled: dsp && bands.length > 0, bands, preamp_db: dsp && !d.autoPreamp ? Math.min(0, +d.preampDb || 0) : 'auto' };
  // MIKU's crossfeed feed (direct vs crossfed level in dB) → the mix amount k: k / (1 - k) = 10^(-feed / 20)
  const cf = d.crossfeed || {};
  const r = Math.pow(10, -(Number.isFinite(+cf.feed) ? +cf.feed : 4.5) / 20);
  // (Bauer's bs2b, as MIKU's own cores: the direct sound a shelf that keeps a centred sound's highs)
  j.crossfeed = { enabled: dsp && !!cf.on, fc: clamp(+cf.fc || 700, 100, 3000), amount: clamp(r / (1 + r), 0, 1), model: 'bs2b' };
  // mono / width, swap, balance, polarity, delay per channel, limiter (Daphne's channel stage)
  j.channel = dsp ? {
    width: clamp(Number.isFinite(+d.width) ? +d.width / 100 : 1, 0, 2), mono: !!d.mono, swap: !!d.swap,
    balance: clamp(+d.balance || 0, -1, 1), invert: !!d.invert,
    delay_l_ms: clamp(+d.delayL || 0, 0, 20), delay_r_ms: clamp(+d.delayR || 0, 0, 20), limiter: !!d.limiter,
  } : { width: 1, mono: false, swap: false, balance: 0, invert: false, delay_l_ms: 0, delay_r_ms: 0, limiter: false };

  if (staged) j.stage = stageOf(st, linear, dsp);
  j.match = { measure: dsp, compare: cmp };

  const digital = volumeModeOf(s) === 'digital';
  const db = s.muted ? -120 : clamp(+s.volumeDb || 0, -120, 0);
  j.volume = { mode: digital ? 'digital' : 'fixed', db: digital ? db : 0 };
  j.headroom_db = clamp(replayGainDb(host, s, t), -24, 24);
  j.dsd_modulator = { order: o.order, osr: o.osr };
  j.design = { threads: o.threads, cache_limit_mb: o.cacheLimitMb };
  return j;
}

module.exports = { DaphneOptions, build, upsamplerOf, replayGainDb, volumeModeOf, exclusive };

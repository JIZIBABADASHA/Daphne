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
  const dsp = !!d.enabled;
  const bands = [];
  const band = b => {
    const type = bandType(b.type);
    const q = type === 'LS' || type === 'HS' ? shelfSlope(+b.q || 0.707, +b.gain || 0) : +b.q || 0.707;
    bands.push({ type, f: +b.fc || 1000, q: clamp(q, 0.05, 30), gain_db: +b.gain || 0, on: b.on !== false });
  };
  // MIKU's pro stage: bands on one channel or mid / side, the linear-phase EQ (MIKU's types and Q: the stage designs
  // them as MIKU does), the impulse response and the three-band compressor
  const chOf = b => (['L', 'R', 'M', 'S'].includes(b.ch) ? b.ch : 'LR');
  const live = b => b.on !== false && (['LP', 'LPQ', 'HP', 'HPQ'].includes(String(b.type || 'PK').toUpperCase()) || Math.abs(+b.gain || 0) >= 1e-6);
  const proType = t => ({ LS: 'LSC', HS: 'HSC', LPQ: 'LP', HPQ: 'HP' })[String(t || 'PK').toUpperCase()] || (['LSC', 'HSC', 'LP', 'HP'].includes(String(t).toUpperCase()) ? String(t).toUpperCase() : 'PK');
  const proBand = b => ({ type: proType(b.type), f: clamp(+b.fc || 1000, 1, 100000), q: clamp(+b.q || 0.707, 0.05, 40), gain_db: clamp(+b.gain || 0, -30, 30) });
  const linear = dsp && !!d.linPhase, lin = [], chBands = [];
  const lrBand = b => (linear ? (live(b) && lin.push(proBand(b))) : band(b));
  if (dsp && d.eqOn)
    for (const b of d.bands || []) {
      if (chOf(b) === 'LR') lrBand(b);
      else if (live(b)) chBands.push({ ...proBand(b), ch: chOf(b) });
    }
  // loudness: MIKU's own shelves (Dsp.cs LoudnessBands): up to +8 dB at 100 Hz and +4 dB at 10 kHz
  const ls = clamp(Number.isFinite(+d.loudness) ? +d.loudness : 50, 0, 100) / 100;
  if (dsp && d.loudnessOn && ls > 0) { lrBand({ type: 'LSC', fc: 100, gain: 8 * ls, q: 0.7 }); lrBand({ type: 'HSC', fc: 10000, gain: 4 * ls, q: 0.7 }); }
  const conv = d.conv || {}, comp = d.comp || {}, cb = Array.isArray(comp.bands) ? comp.bands : [];
  j.pro = {
    bands: chBands, linear: lin,
    ir: { path: dsp && conv.on && conv.path ? String(conv.path) : '', gain_db: clamp(+conv.gainDb || 0, -24, 12) },
    comp: {
      enabled: dsp && !!comp.on, lo: clamp(+comp.lo || 200, 40, 2000), hi: clamp(+comp.hi || 4000, 500, 16000),
      attack_ms: clamp(+comp.attack || 10, 0.1, 200), release_ms: clamp(+comp.release || 150, 5, 2000),
      bands: [0, 1, 2].map(i => ({ thr_db: clamp(Number.isFinite(+(cb[i] || {}).thr) ? +cb[i].thr : -20, -60, 0), ratio: clamp(+(cb[i] || {}).ratio || 2, 1, 20), makeup_db: clamp(+(cb[i] || {}).gain || 0, -12, 12) })),
    },
    auto_preamp: d.autoPreamp !== false,
  };
  j.eq = { enabled: dsp && bands.length > 0, bands, preamp_db: dsp && !d.autoPreamp ? Math.min(0, +d.preampDb || 0) : 'auto' };
  // MIKU's crossfeed feed (direct vs crossfed level in dB) → the mix amount k: k / (1 - k) = 10^(-feed / 20)
  const cf = d.crossfeed || {};
  const r = Math.pow(10, -(Number.isFinite(+cf.feed) ? +cf.feed : 4.5) / 20);
  j.crossfeed = { enabled: dsp && !!cf.on, fc: clamp(+cf.fc || 700, 100, 3000), amount: clamp(r / (1 + r), 0, 1) };
  // mono / width, swap, balance, polarity, delay per channel, limiter (Daphne's channel stage)
  j.channel = dsp ? {
    width: clamp(Number.isFinite(+d.width) ? +d.width / 100 : 1, 0, 2), mono: !!d.mono, swap: !!d.swap,
    balance: clamp(+d.balance || 0, -1, 1), invert: !!d.invert,
    delay_l_ms: clamp(+d.delayL || 0, 0, 20), delay_r_ms: clamp(+d.delayR || 0, 0, 20), limiter: !!d.limiter,
  } : { width: 1, mono: false, swap: false, balance: 0, invert: false, delay_l_ms: 0, delay_r_ms: 0, limiter: false };

  const digital = volumeModeOf(s) === 'digital';
  const db = s.muted ? -120 : clamp(+s.volumeDb || 0, -120, 0);
  j.volume = { mode: digital ? 'digital' : 'fixed', db: digital ? db : 0 };
  j.headroom_db = clamp(replayGainDb(host, s, t), -24, 24);
  j.dsd_modulator = { order: o.order, osr: o.osr };
  j.design = { threads: o.threads, cache_limit_mb: o.cacheLimitMb };
  return j;
}

module.exports = { DaphneOptions, build, upsamplerOf, replayGainDb, volumeModeOf, exclusive };

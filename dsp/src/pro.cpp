#include "daphne/dsp/pro.h"

#include <fstream>
#include <iterator>
#include <sys/stat.h>

namespace daphne::dsp {

namespace pro {

ConvState::ConvState(int b, int c) : B(b), cap(c) {
    const size_t sz = static_cast<size_t>(c) * (b + 1);
    for (auto* v : {&xr, &xi, &yr, &yi}) v->assign(sz, 0.0);
    for (auto* v : {&inL, &inR, &outL, &outR, &lastL, &lastR}) v->assign(static_cast<size_t>(b), 0.0);
    for (auto* v : {&wr, &wi, &w2r, &w2i}) v->assign(2 * static_cast<size_t>(b), 0.0);
    tr.assign(static_cast<size_t>(b) + 1, 0.0);
    ti.assign(static_cast<size_t>(b) + 1, 0.0);
    fft = FftTables::get(2 * b);
}

void Convolver::set_kernel(const Kernel* nk, ConvState* spare) {
    if (!nk) {
        on_ = false;
        return;
    }
    on_ = true;
    if (nk == k_) return;
    if (!k_ || nk->B != s_.B) {
        // a fresh start: empty history, dry until the wet output holds signal (the kernel's latency: the block plus a
            // linear-phase FIR's half length; earlier it would be the empty history, a gap), then a fade
        if (!spare || spare->B != nk->B || spare->cap < nk->P) return;   // no buffers for it: stay as is
        std::swap(s_, *spare);
        std::fill(s_.xr.begin(), s_.xr.end(), 0.0), std::fill(s_.xi.begin(), s_.xi.end(), 0.0);
        std::fill(s_.yr.begin(), s_.yr.end(), 0.0), std::fill(s_.yi.begin(), s_.yi.end(), 0.0);
        for (auto* v : {&s_.inL, &s_.inR, &s_.outL, &s_.outR, &s_.lastL, &s_.lastR}) std::fill(v->begin(), v->end(), 0.0);
        k_ = nk, prev_ = nullptr, mix_ = 0, warm_ = nk->latency, step_ = 1.0 / nk->B, pos_ = 0, head_ = 0;
        return;
    }
    if (nk->P > s_.cap) {
        if (!spare || spare->B != s_.B || spare->cap < nk->P) return;
        // the history, newest first, into slots 0, -1, ... of the larger ring; the rest comes along
        const int B = s_.B, cap = spare->cap;
        for (int s = 0; s < s_.cap; ++s) {
            const size_t from = static_cast<size_t>(((head_ - s) % s_.cap + s_.cap) % s_.cap) * (B + 1);
            const size_t to = static_cast<size_t>((cap - s) % cap) * (B + 1);
            std::copy_n(&s_.xr[from], B + 1, &spare->xr[to]), std::copy_n(&s_.xi[from], B + 1, &spare->xi[to]);
            std::copy_n(&s_.yr[from], B + 1, &spare->yr[to]), std::copy_n(&s_.yi[from], B + 1, &spare->yi[to]);
        }
        std::swap(s_.xr, spare->xr), std::swap(s_.xi, spare->xi), std::swap(s_.yr, spare->yr), std::swap(s_.yi, spare->yi);
        std::swap(s_.cap, spare->cap);
        head_ = 0;
    }
    if (!prev_) prev_ = k_;   // several swaps before the next block: fade from the one playing
    k_ = nk;
}

void Convolver::reset() {
    k_ = prev_ = nullptr;
    on_ = false;
    mix_ = 0;
}

void Convolver::process(double& l, double& r) {
    if (!k_) return;
    s_.inL[static_cast<size_t>(pos_)] = l, s_.inR[static_cast<size_t>(pos_)] = r;
    const double wl = s_.outL[static_cast<size_t>(pos_)], wr = s_.outR[static_cast<size_t>(pos_)];
    if (++pos_ == s_.B) {
        pos_ = 0;
        block();
    }
    if (on_) {
        if (warm_ > 0) --warm_;
        else if (mix_ < 1) mix_ = std::min(1.0, mix_ + step_);
    } else if ((mix_ = std::max(0.0, mix_ - step_)) == 0) {
        k_ = prev_ = nullptr;
        return;
    }
    if (mix_ >= 1) {
        l = wl, r = wr;
        return;
    }
    l = l * (1 - mix_) + wl * mix_;
    r = r * (1 - mix_) + wr * mix_;
}

void Convolver::block() {
    const int B = s_.B, N = 2 * B, P1 = B + 1;
    auto &wr = s_.wr, &wi = s_.wi;
    for (int i = 0; i < B; ++i) wr[i] = s_.lastL[i], wi[i] = s_.lastR[i], wr[B + i] = s_.inL[i], wi[B + i] = s_.inR[i];
    std::copy(s_.inL.begin(), s_.inL.end(), s_.lastL.begin());
    std::copy(s_.inR.begin(), s_.inR.end(), s_.lastR.begin());
    s_.fft->transform(wr.data(), wi.data(), false);
    head_ = (head_ + 1) % s_.cap;
    const size_t h = static_cast<size_t>(head_) * P1;
    for (int i = 0; i <= B; ++i) {
        const int j = (N - i) & (N - 1);
        s_.xr[h + i] = (wr[i] + wr[j]) * 0.5, s_.xi[h + i] = (wi[i] - wi[j]) * 0.5;
        s_.yr[h + i] = (wi[i] + wi[j]) * 0.5, s_.yi[h + i] = (wr[j] - wr[i]) * 0.5;
    }
    accumulate(*k_, wr, wi);
    const double inv = 1.0 / N;
    if (prev_) {
        accumulate(*prev_, s_.w2r, s_.w2i);
        for (int i = 0; i < B; ++i) {   // old kernel out, new kernel in, over this block
            const double m = static_cast<double>(i + 1) / B;
            s_.outL[i] = (wr[B + i] * m + s_.w2r[B + i] * (1 - m)) * inv;
            s_.outR[i] = (wi[B + i] * m + s_.w2i[B + i] * (1 - m)) * inv;
        }
        prev_ = nullptr;
        return;
    }
    for (int i = 0; i < B; ++i) s_.outL[i] = wr[B + i] * inv, s_.outR[i] = wi[B + i] * inv;
}

void Convolver::accumulate(const Kernel& k, std::vector<double>& orr, std::vector<double>& oi) {
    const int B = s_.B, N = 2 * B, P1 = B + 1, cap = s_.cap, P = std::min(k.P, cap);
    double *aLr = orr.data(), *aLi = oi.data(), *aRr = s_.tr.data(), *aRi = s_.ti.data();
    std::fill(orr.begin(), orr.end(), 0.0), std::fill(oi.begin(), oi.end(), 0.0);
    std::fill(s_.tr.begin(), s_.tr.end(), 0.0), std::fill(s_.ti.begin(), s_.ti.end(), 0.0);
    for (int p = 0; p < P; ++p) {
        const size_t s = static_cast<size_t>(((head_ - p) % cap + cap) % cap) * P1, q = static_cast<size_t>(p) * P1;
        const double *Xr = &s_.xr[s], *Xi = &s_.xi[s], *Yr = &s_.yr[s], *Yi = &s_.yi[s];
        const double *HLr = &k.hLr[q], *HLi = &k.hLi[q], *HRr = &k.hRr[q], *HRi = &k.hRi[q];
        for (int i = 0; i <= B; ++i) {
            aLr[i] += Xr[i] * HLr[i] - Xi[i] * HLi[i], aLi[i] += Xr[i] * HLi[i] + Xi[i] * HLr[i];
            aRr[i] += Yr[i] * HRr[i] - Yi[i] * HRi[i], aRi[i] += Yr[i] * HRi[i] + Yi[i] * HRr[i];
        }
    }
    // upper half from conjugate symmetry: Z[N-j] = conj(YL[j]) + i conj(YR[j])
    for (int j = 1; j < B; ++j) orr[N - j] = aLr[j] + aRi[j], oi[N - j] = aRr[j] - aLi[j];
    for (int i = 0; i <= B; ++i) {
        const double lr = aLr[i], li = aLi[i];
        orr[i] = lr - aRi[i], oi[i] = li + aRr[i];
    }
    s_.fft->transform(orr.data(), oi.data(), true);
}

void Compressor::set(const CompParams* p) {
    if (!p) {
        on_ = false;
        return;
    }
    if (!running_) {
        std::fill(std::begin(z_), std::end(z_), 0.0), std::fill(std::begin(env_), std::end(env_), 0.0);
        g_[0] = g_[1] = g_[2] = 1, mix_ = 0;
    }
    p_ = *p, running_ = true, on_ = true;
}

void Compressor::reset() {
    running_ = on_ = false;
    mix_ = 0;
}

namespace {
double run(const double* c, double* z, double x) {
    const double y = c[0] * x + z[0];
    z[0] = c[1] * x - c[3] * y + z[1];
    z[1] = c[2] * x - c[4] * y;
    return y;
}
}  // namespace

double Compressor::gain(int b, double level) {
    double e = env_[b];
    e += (level - e) * (level > e ? p_.att : p_.rel);
    env_[b] = e;
    const double db = 20 * std::log10(e + 1e-12);
    const double target = std::pow(10, (CompParams::gainDb(db, p_.thr[b], p_.ratio[b]) + p_.makeup[b]) / 20);
    return g_[b] += (target - g_[b]) * p_.smooth;
}

void Compressor::process(double& l, double& r) {
    if (!running_) return;
    double* z = z_;
    double lowL = run(p_.loLp, z + 0, run(p_.loLp, z + 2, l)), lowR = run(p_.loLp, z + 4, run(p_.loLp, z + 6, r));
    const double restL = run(p_.loHp, z + 8, run(p_.loHp, z + 10, l)), restR = run(p_.loHp, z + 12, run(p_.loHp, z + 14, r));
    const double midL = run(p_.hiLp, z + 16, run(p_.hiLp, z + 18, restL)), midR = run(p_.hiLp, z + 20, run(p_.hiLp, z + 22, restR));
    const double highL = run(p_.hiHp, z + 24, run(p_.hiHp, z + 26, restL)), highR = run(p_.hiHp, z + 28, run(p_.hiHp, z + 30, restR));
    lowL = run(p_.hiAp, z + 32, lowL), lowR = run(p_.hiAp, z + 34, lowR);
    const double g0 = gain(0, std::max(std::abs(lowL), std::abs(lowR)));
    const double g1 = gain(1, std::max(std::abs(midL), std::abs(midR)));
    const double g2 = gain(2, std::max(std::abs(highL), std::abs(highR)));
    // LR4: the bands are in phase with each other (the low one through the high crossover's all-pass)
    const double cl = lowL * g0 + midL * g1 + highL * g2, cr = lowR * g0 + midR * g1 + highR * g2;
    if (on_) mix_ = std::min(1.0, mix_ + p_.fade);
    else if ((mix_ = std::max(0.0, mix_ - p_.fade)) == 0) {
        running_ = false;
        return;
    }
    if (mix_ >= 1) {
        l = cl, r = cr;
        return;
    }
    l = l * (1 - mix_) + cl * mix_;
    r = r * (1 - mix_) + cr * mix_;
}

}  // namespace pro

// ── the block ──

namespace {
double clean(double v, double lo, double hi, double dflt) { return std::isnan(v) ? dflt : std::clamp(v, lo, hi); }

// MIKU's RBJ biquads (Dsp.cs Biquad.Create): b0 b1 b2 a1 a2
void design(const ProBand& b, double rate, double* o) {
    const double f = clean(b.freq, 5.0, rate * 0.49, 1000.0), q = std::clamp(b.q <= 0 ? 0.707 : b.q, 0.05, 40.0);
    const double A = std::pow(10, clean(b.gain_db, -30.0, 30.0, 0.0) / 40), w = 2 * M_PI * f / rate, c = std::cos(w), s = std::sin(w);
    const double al = s / (2 * q), sq = 2 * std::sqrt(A) * al;
    double b0, b1, b2, a0, a1, a2;
    if (b.type == "LSC" || b.type == "LS") {
        b0 = A * ((A + 1) - (A - 1) * c + sq), b1 = 2 * A * ((A - 1) - (A + 1) * c), b2 = A * ((A + 1) - (A - 1) * c - sq);
        a0 = (A + 1) + (A - 1) * c + sq, a1 = -2 * ((A - 1) + (A + 1) * c), a2 = (A + 1) + (A - 1) * c - sq;
    } else if (b.type == "HSC" || b.type == "HS") {
        b0 = A * ((A + 1) + (A - 1) * c + sq), b1 = -2 * A * ((A - 1) + (A + 1) * c), b2 = A * ((A + 1) + (A - 1) * c - sq);
        a0 = (A + 1) - (A - 1) * c + sq, a1 = 2 * ((A - 1) - (A + 1) * c), a2 = (A + 1) - (A - 1) * c - sq;
    } else if (b.type == "LP") {
        b0 = (1 - c) / 2, b1 = 1 - c, b2 = (1 - c) / 2, a0 = 1 + al, a1 = -2 * c, a2 = 1 - al;
    } else if (b.type == "HP") {
        b0 = (1 + c) / 2, b1 = -(1 + c), b2 = (1 + c) / 2, a0 = 1 + al, a1 = -2 * c, a2 = 1 - al;
    } else {
        b0 = 1 + al * A, b1 = -2 * c, b2 = 1 - al * A, a0 = 1 + al / A, a1 = -2 * c, a2 = 1 - al / A;
    }
    o[0] = b0 / a0, o[1] = b1 / a0, o[2] = b2 / a0, o[3] = a1 / a0, o[4] = a2 / a0;
}

double magnitude(const double* c, double f, double rate) {
    const double w = 2 * M_PI * f / rate, nr = c[0] + c[1] * std::cos(w) + c[2] * std::cos(2 * w), ni = -(c[1] * std::sin(w) + c[2] * std::sin(2 * w));
    const double dr = 1 + c[3] * std::cos(w) + c[4] * std::cos(2 * w), di = -(c[3] * std::sin(w) + c[4] * std::sin(2 * w));
    return std::sqrt((nr * nr + ni * ni) / (dr * dr + di * di));
}

int group(char ch) { return ch == 'R' ? 1 : ch == 'M' ? 2 : ch == 'S' ? 3 : 0; }
}  // namespace

bool Pro::load_ir(const std::string& path, double rate, std::vector<double>& l, std::vector<double>& r) {
    static std::mutex m;
    static std::map<std::string, std::pair<std::vector<double>, std::vector<double>>> cache;
    if (path.empty()) return false;
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return false;
    const std::string key = path + "|" + std::to_string(static_cast<long long>(st.st_mtime)) + "|" + std::to_string(st.st_size) + "|" + std::to_string(rate);
    {
        std::lock_guard<std::mutex> lock(m);
        auto it = cache.find(key);
        if (it != cache.end()) {
            l = it->second.first, r = it->second.second;
            return true;
        }
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<std::vector<double>> ch;
    int src = 0;
    if (!pro::readWav(bytes, ch, src) || ch.empty()) return false;
    l = ch[0], r = ch.size() > 1 ? ch[1] : ch[0];
    if (std::abs(src - rate) > 0.5) {
        l = pro::resample(l, src, rate);
        r = ch.size() > 1 ? pro::resample(r, src, rate) : l;
    }
    if (l.size() > static_cast<size_t>(pro::MaxTaps)) l.resize(pro::MaxTaps);
    if (r.size() > static_cast<size_t>(pro::MaxTaps)) r.resize(pro::MaxTaps);
    std::lock_guard<std::mutex> lock(m);
    if (cache.size() > 8) cache.clear();
    cache[key] = {l, r};
    return true;
}

Pro::~Pro() = default;

void Pro::set_params(const ProParams& p) {
    auto b = std::make_unique<Built>();
    b->seq = ++seq_;
    std::vector<double> boost_grid;
    for (const ProBand& x : p.bands) {
        const int g = group(x.ch);
        if (b->n[g] >= kMaxBands) continue;
        design(x, rate_, b->sec[g][b->n[g]++].c);
    }
    // the kernel: the linear-phase bands and / or the impulse response (the last one is kept)
    const bool conv = !p.ir_path.empty();
    const double ir_gain = clean(p.ir_gain_db, -24.0, 12.0, 0.0);
    std::string key;
    if (!p.linear.empty() || conv) {
        key = std::to_string(rate_);
        char buf[160];
        for (const ProBand& x : p.linear) {
            std::snprintf(buf, sizeof buf, "|%s,%.17g,%.17g,%.17g", x.type.c_str(), x.freq, x.gain_db, x.q);
            key += buf;
        }
        if (conv) {
            struct stat st{};
            const bool ok = stat(p.ir_path.c_str(), &st) == 0;
            key += "|ir|" + p.ir_path + "|" + std::to_string(ir_gain) + "|" + (ok ? std::to_string(static_cast<long long>(st.st_mtime)) : "-");
        }
    }
    if (key != kernel_key_) {
        kernel_key_ = key;
        kernel_.reset();
        kernel_peak_ = 0.0;
        if (!key.empty()) {
            std::vector<double> fir, irl, irr;
            if (!p.linear.empty()) {
                const auto bands = p.linear;
                fir = pro::linearPhase(
                    [&](double f) {
                        double m = 1;
                        for (const ProBand& x : bands) m *= pro::analogMagnitude(x.type, x.freq, x.gain_db, x.q, f);
                        return m;
                    },
                    rate_, pro::linearPhaseTaps(rate_));
            }
            if (conv && load_ir(p.ir_path, rate_, irl, irr)) {
                const double k = std::pow(10, ir_gain / 20);
                for (double& v : irl) v *= k;
                for (double& v : irr) v *= k;
            }
            if (!fir.empty() || !irl.empty()) {
                const auto kl = irl.empty() ? fir : fir.empty() ? irl : pro::convolve(fir, irl, pro::MaxTaps);
                const auto kr = irr.empty() ? fir : fir.empty() ? irr : pro::convolve(fir, irr, pro::MaxTaps);
                kernel_ = pro::Kernel::fromTaps(kl, kr, rate_, fir.empty() ? 0 : static_cast<int>(fir.size() / 2));
                kernel_peak_ = std::max(pro::peakDb(kl), pro::peakDb(kr));
            }
        }
    }
    b->kernel = kernel_;
    if (kernel_) b->spare = std::make_unique<pro::ConvState>(kernel_->B, kernel_->P);
    if (p.comp) {
        b->comp = true;
        b->comp_params = *pro::CompParams::build(p.comp_lo, p.comp_hi, p.comp_attack_ms, p.comp_release_ms, p.comp_bands, rate_);
    }
    if (p.auto_preamp) {
        // the bands' largest boost (on any channel), the kernel's peak and the largest makeup gain
        double boost = 0;
        for (int g = 0; g < 4; ++g)
            for (int i = 0; i <= 240; ++i) {
                const double f = 20 * std::pow(1000, i / 240.0);
                if (f >= rate_ * 0.49) break;
                double m = 1;
                for (int k = 0; k < b->n[g]; ++k) m *= magnitude(b->sec[g][k].c, f, rate_);
                boost = std::max(boost, 20 * std::log10(m));
            }
        if (kernel_) boost += std::max(0.0, kernel_peak_);
        if (b->comp) boost += std::max({0.0, b->comp_params.makeup[0], b->comp_params.makeup[1], b->comp_params.makeup[2]});
        if (boost > 0) b->pre = std::pow(10, -(boost + 0.1) / 20);
    }
    b->identity = !b->kernel && !b->comp && b->n[0] + b->n[1] + b->n[2] + b->n[3] == 0 && b->pre == 1.0;
    want_identity_.store(b->identity, std::memory_order_relaxed);
    if (kernel_) kept_.push_back({kernel_, b->seq});
    sweep();
    box_.post(std::move(b));
}

// Kernels of earlier posts are freed once the audio thread no longer holds them: it publishes, after
// every process(), the ones its convolver holds and the newest post it took; it only takes kernels from
// posts, so one of an older post held by neither is out of its reach.
void Pro::sweep() {
    const pro::Kernel *a = using_k_.load(std::memory_order_acquire), *b = using_prev_.load(std::memory_order_acquire);
    const uint64_t taken = taken_seq_.load(std::memory_order_acquire);
    kept_.erase(std::remove_if(kept_.begin(), kept_.end(),
                               [&](const Kept& k) { return k.seq < taken && k.k.get() != a && k.k.get() != b && k.k != kernel_; }),
                kept_.end());
}

void Pro::prepare(const Format& in) {
    fmt_ = in;
    ramp_len_ = std::max(1, static_cast<int>(std::lround(0.02 * std::max(1, in.rate))));
    reset();
}

void Pro::reset() {
    std::memset(z_, 0, sizeof z_);
    std::memset(oz_, 0, sizeof oz_);
    conv_.reset();
    comp_.reset();
    glide_ = xfade_ = 0;
    if (const Built* b = box_.take()) adopt(*b, true);
    else if (const Built* c = box_.current()) adopt(*c, true);
    using_k_.store(conv_.kernel(), std::memory_order_release);
    using_prev_.store(conv_.previous(), std::memory_order_release);
}

void Pro::adopt(const Built& b, bool jump) {
    const bool same = std::equal(std::begin(n_), std::end(n_), std::begin(b.n));
    if (jump || (!same && xfade_ == 0 && glide_ == 0 && n_[0] + n_[1] + n_[2] + n_[3] == 0 && b.n[0] + b.n[1] + b.n[2] + b.n[3] == 0)) {
        std::copy(std::begin(b.n), std::end(b.n), n_);
        for (int g = 0; g < 4; ++g) std::copy(b.sec[g], b.sec[g] + kMaxBands, cur_[g]);
        glide_ = xfade_ = 0;
    } else if (same) {
        // the same sections: the coefficients move there over 20 ms
        for (int g = 0; g < 4; ++g)
            for (int k = 0; k < n_[g]; ++k) {
                target_[g][k] = b.sec[g][k];
                for (int c = 0; c < 5; ++c) step_[g][k].c[c] = (b.sec[g][k].c[c] - cur_[g][k].c[c]) / ramp_len_;
            }
        glide_ = ramp_len_;
    } else {
        // other sections: the old ones keep running and fade out while the new ones (from rest) fade in
        if (glide_) {
            for (int g = 0; g < 4; ++g) std::copy(target_[g], target_[g] + n_[g], cur_[g]);
            glide_ = 0;
        }
        std::copy(std::begin(n_), std::end(n_), old_n_);
        std::memcpy(old_, cur_, sizeof old_);
        std::memcpy(oz_, z_, sizeof oz_);
        std::copy(std::begin(b.n), std::end(b.n), n_);
        for (int g = 0; g < 4; ++g) std::copy(b.sec[g], b.sec[g] + kMaxBands, cur_[g]);
        std::memset(z_, 0, sizeof z_);
        xfade_ = ramp_len_;
    }
    pre_target_ = b.pre;
    if (jump) pre_ = pre_target_, pre_left_ = 0;
    else if (pre_ != pre_target_) pre_left_ = ramp_len_, pre_step_ = (pre_target_ - pre_) / ramp_len_;
    conv_.set_kernel(b.kernel.get(), b.spare.get());
    comp_.set(b.comp ? &b.comp_params : nullptr);
    latency_.store(b.kernel ? b.kernel->latency : 0, std::memory_order_relaxed);
    taken_seq_.store(b.seq, std::memory_order_release);
}

bool Pro::is_identity() const {
    return fmt_.channels != 2 || (want_identity_.load(std::memory_order_relaxed) && n_[0] + n_[1] + n_[2] + n_[3] == 0 && !xfade_ && !glide_ &&
                                  pre_ == 1.0 && !pre_left_ && !conv_.running() && !comp_.running());
}

namespace {
inline double sec_run(const double* c, double* z, double x) {
    const double y = c[0] * x + z[0];
    z[0] = c[1] * x - c[3] * y + z[1];
    z[1] = c[2] * x - c[4] * y;
    return y;
}
}  // namespace

int Pro::process(const double* in, int frames, double* out) {
    const int ch = fmt_.channels;
    if (ch == 2)
        if (const Built* b = box_.take()) adopt(*b, false);
    const bool bands = n_[0] + n_[1] + n_[2] + n_[3] > 0 || xfade_ > 0;
    if (ch != 2 || (!bands && pre_ == 1.0 && !pre_left_ && !conv_.running() && !comp_.running())) {
        if (in != out) std::copy(in, in + static_cast<size_t>(frames) * ch, out);
        return frames;
    }
    for (int i = 0; i < frames; ++i) {
        double l = in[2 * i], r = in[2 * i + 1];
        if (pre_left_ > 0) {
            if (--pre_left_ == 0) pre_ = pre_target_;
            else pre_ += pre_step_;
        }
        l *= pre_, r *= pre_;
        if (bands) {
            if (glide_ > 0) {
                const bool last = --glide_ == 0;
                for (int g = 0; g < 4; ++g)
                    for (int k = 0; k < n_[g]; ++k)
                        if (last) cur_[g][k] = target_[g][k];
                        else for (int c = 0; c < 5; ++c) cur_[g][k].c[c] += step_[g][k].c[c];
            }
            // L, R, then mid / side
            auto apply = [](Sec (*sec)[kMaxBands], double (*z)[kMaxBands][2], const int* n, double& a, double& b) {
                for (int k = 0; k < n[0]; ++k) a = sec_run(sec[0][k].c, z[0][k], a);
                for (int k = 0; k < n[1]; ++k) b = sec_run(sec[1][k].c, z[1][k], b);
                if (n[2] + n[3] > 0) {
                    double m = (a + b) * 0.5, s = (a - b) * 0.5;
                    for (int k = 0; k < n[2]; ++k) m = sec_run(sec[2][k].c, z[2][k], m);
                    for (int k = 0; k < n[3]; ++k) s = sec_run(sec[3][k].c, z[3][k], s);
                    a = m + s, b = m - s;
                }
            };
            if (xfade_ > 0) {
                double ol = l, orr = r;
                apply(old_, oz_, old_n_, ol, orr);
                apply(cur_, z_, n_, l, r);
                const double m = static_cast<double>(xfade_--) / ramp_len_;   // the old share
                l = l * (1 - m) + ol * m, r = r * (1 - m) + orr * m;
            } else {
                apply(cur_, z_, n_, l, r);
            }
        }
        if (conv_.running()) conv_.process(l, r);
        if (comp_.running()) comp_.process(l, r);
        out[2 * i] = l, out[2 * i + 1] = r;
    }
    using_k_.store(conv_.kernel(), std::memory_order_release);
    using_prev_.store(conv_.previous(), std::memory_order_release);
    return frames;
}

}  // namespace daphne::dsp

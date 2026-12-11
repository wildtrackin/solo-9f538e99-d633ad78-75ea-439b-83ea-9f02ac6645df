// freeze_core.cpp — 求解核心实现（C++17）
#include "freeze_core.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <sys/resource.h>

namespace freeze {

// ---------------------------------------------------------------------------
// 焓 / 温度分段关系
// ---------------------------------------------------------------------------
double Batch::Engine::HofT(double T) {
    if (T >= -1.0) return 2.0 * T;                 // H = 2T
    if (T >= -5.0) return -2.0 + 27.0 * (T + 1.0); // 27T + 25
    return T - 105.0;                               // T - 105
}

double Batch::Engine::TofH(double H) {
    if (H >= -2.0) return H / 2.0;
    if (H >= -110.0) return (H - 25.0) / 27.0;
    return H + 105.0;
}

double Batch::enthalpyOfT(double T) { return Engine::HofT(T); }
double Batch::tempOfH(double H) { return Engine::TofH(H); }

static double clamp01(double x) { return std::max(0.0, std::min(1.0, x)); }

static double peakRssMb() {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        // Linux: ru_maxrss 单位 KiB
        return static_cast<double>(ru.ru_maxrss) / 1024.0;
    }
    return -1.0;
}

// ---------------------------------------------------------------------------
// 引擎初始化
// ---------------------------------------------------------------------------
void Batch::Engine::initUniform(double T0, int nIn, double dtIn) {
    n = nIn;
    dt = dtIn;
    dx = kHalfThickness / static_cast<double>(n);
    h = kHeatTransfer;
    const int m = n + 1;
    w.assign(m, 0.0);
    w[0] = dx / 2.0;
    for (int j = 1; j < n; ++j) w[j] = dx;
    w[n] = dx / 2.0;
    H.assign(m, HofT(T0));
    T.assign(m, T0);
    t = 0.0;
    tM1 = tM5 = tM18 = -1.0;
    heatQ = 0.0;
    lastHistT = -1.0;
    double inv = 0.0;
    for (int j = 0; j < m; ++j) inv += w[j] * H[j];
    Hinv0 = inv;
    sHw.assign(m, 0.0); sTc.assign(m, 0.0); sF.assign(m, 0.0);
    sSub.assign(m, 0.0); sDiag.assign(m, 1.0); sSup.assign(m, 0.0);
    sDelta.assign(m, 0.0); sRhs.assign(m, 0.0); sCp.assign(m, 0.0);
    sDp.assign(m, 0.0); sHbak.assign(m, 0.0);
}

// ---------------------------------------------------------------------------
// 单步：焓形式向后 Euler + Newton（Jacobian 三对角）
// 方程: F_j = H_j^new - H_j^old - dt * G_j(T(H^new)) = 0
// ---------------------------------------------------------------------------
void Batch::Engine::stepImplicit(double ta, double dtStep) {
    const int m = n + 1;
    const double dx2 = dx * dx;

    std::vector<double>& Hw = sHw;       // Newton 工作未知量（复用缓冲）
    std::vector<double>& Tc = sTc;
    std::vector<double>& F = sF;
    std::vector<double>& sub = sSub;
    std::vector<double>& diag = sDiag;
    std::vector<double>& sup = sSup;
    std::vector<double>& delta = sDelta;
    std::vector<double>& rhs = sRhs;
    std::vector<double>& cp = sCp;
    std::vector<double>& dp = sDp;
    Hw = H;

    auto heatCap = [](double Tv) {
        if (Tv >= -1.0) return 2.0;
        if (Tv >= -5.0) return 27.0;
        return 1.0;
    };

    for (int it = 0; it < 30; ++it) {
        for (int j = 0; j < m; ++j) Tc[j] = TofH(Hw[j]);

        double maxF = 0.0;
        for (int j = 0; j < m; ++j) {
            double G;
            if (j == 0) {
                G = 2.0 * (Tc[1] - Tc[0]) / dx2;
            } else if (j == n) {
                G = 2.0 * (Tc[n - 1] - Tc[n]) / dx2
                    - 2.0 * h * (Tc[n] - ta) / dx;
            } else {
                G = (Tc[j + 1] - 2.0 * Tc[j] + Tc[j - 1]) / dx2;
            }
            F[j] = Hw[j] - H[j] - dtStep * G;
            maxF = std::max(maxF, std::fabs(F[j]));
        }
        if (maxF < 1e-12) break;

        // J = I - dt * A * diag(g), g_j = dT/dH = 1/C(T)
        for (int j = 0; j < m; ++j) {
            double g = 1.0 / heatCap(Tc[j]);
            if (j == 0) {
                diag[j] = 1.0 - dtStep * (-2.0 / dx2) * g;
                sup[j]  = -dtStep * (2.0 / dx2) * (1.0 / heatCap(Tc[1]));
                sub[j]  = 0.0;
            } else if (j == n) {
                diag[j] = 1.0 - dtStep * (-2.0 / dx2 - 2.0 * h / dx) * g;
                sub[j]  = -dtStep * (2.0 / dx2) * (1.0 / heatCap(Tc[n - 1]));
                sup[j]  = 0.0;
            } else {
                diag[j] = 1.0 - dtStep * (-2.0 / dx2) * g;
                sub[j]  = -dtStep * (1.0 / dx2) * (1.0 / heatCap(Tc[j - 1]));
                sup[j]  = -dtStep * (1.0 / dx2) * (1.0 / heatCap(Tc[j + 1]));
            }
            rhs[j] = -F[j];
        }

        // Thomas 解 J * delta = -F
        cp[0] = sup[0] / diag[0];
        dp[0] = rhs[0] / diag[0];
        for (int j = 1; j < m; ++j) {
            double denom = diag[j] - sub[j] * cp[j - 1];
            cp[j] = (j < n ? sup[j] / denom : 0.0);
            dp[j] = (rhs[j] - sub[j] * dp[j - 1]) / denom;
        }
        delta[m - 1] = dp[m - 1];
        for (int j = m - 2; j >= 0; --j) delta[j] = dp[j] - cp[j] * delta[j + 1];

        for (int j = 0; j < m; ++j) Hw[j] += delta[j];
    }

    H = Hw;
    for (int j = 0; j < m; ++j) T[j] = TofH(H[j]);

    // 与离散更新同口径的边界散热累计（隐式新表面温度），保证能量恒等式
    heatQ += h * (T[n] - ta) * dtStep;
}

// 中心温度在 [t0,t1] 间下行穿越阈值时，线性插值定位首次时刻（仅记首次）
void Batch::Engine::markCrossings(double t0, double tc0, double t1, double tc1) {
    auto cross = [&](double thr, double& mark) {
        if (mark >= 0.0) return;
        if (tc0 >= thr && tc1 <= thr) {
            double denom = tc0 - tc1;
            double f = (denom > 1e-15) ? (tc0 - thr) / denom : 0.0;
            f = clamp01(f);
            mark = t0 + f * (t1 - t0);
        }
    };
    cross(-1.0, tM1);
    cross(-5.0, tM5);
    cross(-18.0, tM18);
}

void Batch::Engine::pushHist(std::vector<Point>* outHist, bool force) {
    if (!outHist) return;
    if (force || lastHistT < 0.0 || t - lastHistT >= 0.02 - 1e-12) {
        outHist->push_back(Point{t, T[0], T[n]});
        lastHistT = t;
    }
}

// 推进一个宏步（必要时对含中心穿越的区间做 8 子步细化以提高事件时刻精度）
void Batch::Engine::macroAdvance(double ta, double macro,
                                  std::vector<Point>* hist) {
    const double t0 = t;
    const double tc0 = T[0];
    sHbak = H;
    const double Qbak = heatQ;

    stepImplicit(ta, macro);
    const double t1 = t0 + macro;
    t = t1;

    bool crossed = false;
    if (tM1 < 0.0 && tc0 >= -1.0 && T[0] <= -1.0) crossed = true;
    if (tM5 < 0.0 && tc0 >= -5.0 && T[0] <= -5.0) crossed = true;
    if (tM18 < 0.0 && tc0 >= -18.0 && T[0] <= -18.0) crossed = true;

    if (crossed) {
        H = sHbak;
        heatQ = Qbak;
        t = t0;
        const int K = 8;
        const double sub = macro / K;
        double tp = t0;
        double tcp = tc0;
        for (int k = 0; k < K; ++k) {
            stepImplicit(ta, sub);
            const double tn = t0 + (k + 1) * sub;
            t = tn;
            markCrossings(tp, tcp, tn, T[0]);
            tp = tn;
            tcp = T[0];
        }
    } else {
        markCrossings(t0, tc0, t1, T[0]);
    }
    pushHist(hist, false);
}

void Batch::Engine::advance(double ta, double duration,
                            std::vector<Point>* outHist, double sampleDt) {
    (void)sampleDt;  // 采样间隔固定 0.02（见 pushHist）
    double remaining = duration;
    while (remaining > 1e-15) {
        double macro = std::min(dt, remaining);
        macroAdvance(ta, macro, outHist);
        remaining -= macro;
    }
}

void Batch::Engine::advanceUntil(double ta, double maxExtra, bool needM18,
                                 std::vector<Point>* outHist, double sampleDt) {
    (void)sampleDt;
    const double end = t + maxExtra;
    while (t < end - 1e-12) {
        if (tM5 >= 0.0 && (!needM18 || tM18 >= 0.0)) break;
        double macro = std::min(dt, end - t);
        if (macro <= 1e-15) break;
        macroAdvance(ta, macro, outHist);
    }
}

// ---------------------------------------------------------------------------
// Batch
// ---------------------------------------------------------------------------
Batch::Batch(double D, int gridN, double dt) {
    D_ = (validD(D) ? D : kDefaultD);
    e_.initUniform(5.0, gridN > 0 ? gridN : kDefaultGridN,
                   dt > 0 ? dt : kDefaultDt);
    hist_.push_back(Point{0.0, 5.0, 5.0});
    e_.lastHistT = 0.0;
}

bool Batch::validD(double D, std::string* err) {
    if (!std::isfinite(D) || D <= kDMinExclusive || D > kDMax) {
        if (err) *err = "上限 D 必须满足 0 < D <= 10";
        return false;
    }
    return true;
}

bool Batch::validSegment(double ta, double dur, std::string* err) {
    if (!std::isfinite(ta) || ta < kRegTaMin || ta > kRegTaMax) {
        if (err) *err = "工段风温必须在 [-40, 0] ℃ 范围内";
        return false;
    }
    if (!std::isfinite(dur) || dur <= kDurMinExclusive || dur > kDurMax) {
        if (err) *err = "工段时长必须满足 0 < 时长 <= 10";
        return false;
    }
    return true;
}

bool Batch::validTrialRange(double lo, double hi, std::string* err) {
    if (!std::isfinite(lo) || !std::isfinite(hi) ||
        lo < kTrialTaMin || hi > kTrialTaMax || lo >= hi) {
        if (err) *err = "试算风温区间必须满足 -40 <= lo < hi <= -20";
        return false;
    }
    return true;
}

void Batch::reset(double D) {
    D_ = validD(D) ? D : kDefaultD;
    e_.initUniform(5.0, e_.n, e_.dt);
    seg_.clear();
    hist_.clear();
    hist_.push_back(Point{0.0, 5.0, 5.0});
    e_.lastHistT = 0.0;
    locked_ = false;
    lockTime_ = -1.0;
    lockReason_.clear();
    lastMessage_ = "已新建批次（初温 5℃）";
}

bool Batch::setD(double D, std::string* err) {
    if (locked_) {
        if (err) *err = "批次已降级锁定，不能修改 D，请新建批次";
        return false;
    }
    if (!validD(D, err)) return false;
    D_ = D;
    evaluateLockAfterAdvance();
    return true;
}

void Batch::evaluateLockAfterAdvance() {
    if (locked_) return;
    if (e_.tM1 < 0.0) return;
    const double elapsed = (e_.tM5 >= 0.0) ? (e_.tM5 - e_.tM1)
                                           : (e_.t - e_.tM1);
    const bool completedOver = (e_.tM5 >= 0.0 && elapsed > D_ + 1e-9);
    const bool runningOver = (e_.tM5 < 0.0 && elapsed > D_ + 1e-9);
    if (completedOver || runningOver) {
        locked_ = true;
        lockTime_ = e_.tM1 + D_;
        char buf[256];
        if (e_.tM5 >= 0.0) {
            std::snprintf(buf, sizeof(buf),
                          "冰晶带时长 %.3f 超过上限 D=%.3f（中心 %.3f→%.3f℃，"
                          "时刻 %.3f→%.3f），批次降级锁定",
                          elapsed, D_, -1.0, -5.0, e_.tM1, e_.tM5);
        } else {
            std::snprintf(buf, sizeof(buf),
                          "中心进入冰晶带后经过 %.3f 仍未降至 -5℃，超过上限 D=%.3f，"
                          "批次降级锁定（首次≤-1℃ 时刻 %.3f）",
                          elapsed, D_, e_.tM1);
        }
        lockReason_ = buf;
        lastMessage_ = lockReason_;
    }
}

static void compactHistory(std::vector<Point>& h) {
    while (h.size() > 4000) {
        std::vector<Point> nh;
        nh.reserve(h.size() / 2 + 1);
        for (size_t i = 0; i < h.size(); i += 2) nh.push_back(h[i]);
        if (!nh.empty() && nh.back().t != h.back().t) nh.push_back(h.back());
        h.swap(nh);
    }
}

bool Batch::applySegment(double airTemp, double duration, std::string* err) {
    if (locked_) {
        const std::string m = "批次已降级锁定，拒绝登记新工段；请新建批次";
        if (err) *err = m;
        lastMessage_ = m;
        return false;
    }
    std::string verr;
    if (!validSegment(airTemp, duration, &verr)) {
        if (err) *err = verr;
        lastMessage_ = verr;
        return false;  // 校验失败：任何状态都不改变
    }
    seg_.push_back(Segment{airTemp, duration});
    e_.advance(airTemp, duration, &hist_, 0.02);
    hist_.push_back(Point{e_.t, e_.T[0], e_.T[e_.n]});  // 工段端点必采样
    e_.lastHistT = e_.t;
    compactHistory(hist_);
    evaluateLockAfterAdvance();
    if (locked_) {
        lastMessage_ = lockReason_;
    } else {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "工段 (风温 %.2f℃, 时长 %.2f) 已登记并推进至 t=%.3f",
                      airTemp, duration, e_.t);
        lastMessage_ = buf;
    }
    return true;
}

Batch Batch::cloneForTrial() const {
    return *this;  // 值拷贝（含完整场与标记）
}

TrialResult Batch::trial(double lo, double hi, int bisections) const {
    TrialResult R;
    const auto tStart = std::chrono::steady_clock::now();
    std::string verr;
    if (!validTrialRange(lo, hi, &verr)) {
        R.errorCode = 5;
        R.message = verr;
        R.evalSeconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - tStart).count();
        R.peakRssMb = peakRssMb();
        return R;
    }
    if (bisections < 8) bisections = 8;
    if (bisections > 60) bisections = 60;

    R.nowT = e_.t;

    // 单次候选评估：从当前批次状态克隆，延续到冰晶带完成（必要时到 -18）
    auto evalBand = [&](double ta) -> double {
        Batch q = cloneForTrial();
        q.e_.advanceUntil(ta, 60.0, false, nullptr, 0.02);
        if (q.e_.tM1 < 0.0 || q.e_.tM5 < 0.0)
            return std::numeric_limits<double>::infinity();
        return q.e_.tM5 - q.e_.tM1;
    };
    auto evalFull = [&](double ta) {
        Batch q = cloneForTrial();
        q.e_.advanceUntil(ta, 60.0, true, nullptr, 0.02);
        struct Full { double band, t18, m1, m5; };
        Full f{std::numeric_limits<double>::infinity(), q.e_.tM18,
               q.e_.tM1, q.e_.tM5};
        if (q.e_.tM1 >= 0.0 && q.e_.tM5 >= 0.0) f.band = q.e_.tM5 - q.e_.tM1;
        return f;
    };

    const double epsD = 1e-10;
    auto feasible = [&](double band) {
        return std::isfinite(band) && band <= D_ + epsD;
    };

    // 扫描曲线（供前端绘制 & 诊断），hi -> lo
    const int scanN = kScanPoints;
    R.scanTa.reserve(scanN);
    R.scanBand.reserve(scanN);
    for (int i = 0; i < scanN; ++i) {
        double ta = hi + (lo - hi) * static_cast<double>(i) / (scanN - 1);
        double b = evalBand(ta);
        R.scanTa.push_back(ta);
        R.scanBand.push_back(std::isfinite(b) ? b : 1e9);
    }

    R.bandAtHi = R.scanBand.front();
    R.bandAtLo = R.scanBand.back();

    double taStar;
    if (feasible(R.bandAtHi)) {
        // 区间最暖端 -20 已满足 -> 最高值就是 hi
        taStar = hi;
    } else if (!feasible(R.bandAtLo)) {
        // 最冷端 -40 仍不满足 -> 无解
        R.found = false;
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "在 [-40,-20] 内无可行恒定风温：即使 -40℃ 全程冰晶带时长 "
                      "%.3f > D=%.3f", R.bandAtLo, D_);
        R.message = buf;
        R.evalSeconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - tStart).count();
        R.peakRssMb = peakRssMb();
        return R;
    } else {
        // f(lo) 可行、f(hi) 不可行：二分求 band(Ta)=D 的临界风温
        double l = lo, r = hi;  // l 可行侧（冷），r 不可行侧（暖）
        for (int k = 0; k < bisections; ++k) {
            double m = 0.5 * (l + r);
            if (feasible(evalBand(m))) l = m;
            else r = m;
        }
        taStar = 0.5 * (l + r);
    }

    auto full = evalFull(taStar);
    R.found = true;
    R.airTemp = taStar;
    R.bandDuration = full.band;
    R.bandStart = full.m1;
    R.bandEnd = full.m5;
    R.timeToM18 = full.t18;
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "最高可行恒定风温 %.2f℃（冰晶带时长 %.3f ≤ D=%.3f）；"
                  "中心达 -18℃ 时刻 %.3f",
                  taStar, full.band, D_, full.t18);
    R.message = buf;
    R.evalSeconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - tStart).count();
    R.peakRssMb = peakRssMb();
    return R;
}

std::vector<Point> Batch::trace(double airTemp, double maxExtra) const {
    Batch c = cloneForTrial();
    std::vector<Point> tr;
    tr.reserve(400);
    tr.push_back(Point{c.e_.t, c.e_.T[0], c.e_.T[e_.n]});
    c.e_.lastHistT = c.e_.t;
    c.e_.advanceUntil(airTemp, maxExtra, true, &tr, 0.01);
    if (tr.size() > 6000) compactHistory(tr);
    return tr;
}

BatchState Batch::state() const {
    BatchState s;
    s.D = D_;
    s.gridN = e_.n;
    s.status = locked_ ? 1 : 0;
    s.errorCode = 0;
    s.t = e_.t;
    s.centerTemp = e_.T[0];
    s.surfaceTemp = e_.T[e_.n];
    s.bandStart = e_.tM1;
    s.bandEnd = e_.tM5;
    if (e_.tM1 >= 0.0) {
        s.bandElapsed = (e_.tM5 >= 0.0) ? (e_.tM5 - e_.tM1)
                                         : (e_.t - e_.tM1);
        s.bandDuration = (e_.tM5 >= 0.0) ? (e_.tM5 - e_.tM1) : -1.0;
    }
    s.bandPhase = (e_.tM1 < 0.0) ? 0 : ((e_.tM5 >= 0.0) ? 2 : 1);
    s.progressTemp = clamp01((-1.0 - e_.T[0]) / 4.0);
    s.progressTime = clamp01(s.bandElapsed / D_);
    double invNow = 0.0;
    for (int j = 0; j < e_.n + 1; ++j) invNow += e_.w[j] * e_.H[j];
    s.enthalpyDrop = e_.Hinv0 - invNow;
    s.heatRemoved = e_.heatQ;
    s.energyDiff = std::fabs(s.enthalpyDrop - s.heatRemoved);
    s.lockTime = lockTime_;
    s.lockReason = lockReason_;
    s.message = lastMessage_;
    s.segments = seg_;
    return s;
}

std::vector<double> Batch::profileT() const { return e_.T; }
std::vector<double> Batch::profileH() const { return e_.H; }

// ---------------------------------------------------------------------------
// 二进制序列化
// ---------------------------------------------------------------------------
namespace {
struct Writer {
    std::string b;
    void i32(int32_t v) { char p[4]; std::memcpy(p, &v, 4); b.append(p, 4); }
    void i64(int64_t v) { char p[8]; std::memcpy(p, &v, 8); b.append(p, 8); }
    void f64(double v) { char p[8]; std::memcpy(p, &v, 8); b.append(p, 8); }
    void str(const std::string& s) { i32(static_cast<int32_t>(s.size())); b += s; }
};
struct Reader {
    const char* p; const char* end; bool ok = true;
    Reader(const char* d, int len) : p(d), end(d + len) {}
    bool need(size_t n) { if (p + n > end) { ok = false; return false; } return true; }
    int32_t i32() { int32_t v = 0; if (need(4)) std::memcpy(&v, p, 4); p += 4; return v; }
    double f64() { double v = 0; if (need(8)) std::memcpy(&v, p, 8); p += 8; return v; }
    std::string str() {
        int32_t len = i32();
        if (len < 0 || !need(static_cast<size_t>(len))) { ok = false; return ""; }
        std::string s(p, static_cast<size_t>(len)); p += len; return s;
    }
};
const char MAGIC[8] = {'F','Z','F','R','Z','1','0','1'};
const int32_t VERSION = 1;
}  // namespace

std::string Batch::serialize() const {
    Writer w;
    w.b.append(MAGIC, 8);
    w.i32(VERSION);
    w.i32(e_.n);
    w.f64(D_);
    w.f64(e_.dt);
    w.f64(e_.t);
    w.f64(e_.tM1); w.f64(e_.tM5); w.f64(e_.tM18);
    w.f64(e_.Hinv0); w.f64(e_.heatQ);
    w.i32(locked_ ? 1 : 0);
    w.f64(lockTime_);
    w.str(lockReason_);
    w.i32(static_cast<int32_t>(seg_.size()));
    for (const auto& s : seg_) { w.f64(s.airTemp); w.f64(s.duration); }
    w.i32(static_cast<int32_t>(hist_.size()));
    for (const auto& p : hist_) { w.f64(p.t); w.f64(p.tc); w.f64(p.ts); }
    w.i32(e_.n + 1);
    for (double h : e_.H) w.f64(h);
    return w.b;
}

bool Batch::loadBlob(const std::string& blob) {
    if (blob.size() < 16) return false;
    Reader r(blob.data(), static_cast<int>(blob.size()));
    if (std::memcmp(r.p, MAGIC, 8) != 0) return false;
    r.p += 8;
    int32_t ver = r.i32();
    if (ver != VERSION || !r.ok) return false;
    int n = r.i32();
    double D = r.f64();
    double dt = r.f64();
    double t = r.f64();
    double tM1 = r.f64(), tM5 = r.f64(), tM18 = r.f64();
    double Hinv0 = r.f64(), heatQ = r.f64();
    int locked = r.i32();
    double lockTime = r.f64();
    std::string reason = r.str();
    int segN = r.i32();
    if (!r.ok || n <= 0 || n > 100000 || segN < 0 || segN > 100000) return false;
    std::vector<Segment> segs(segN);
    for (int i = 0; i < segN; ++i) {
        segs[i].airTemp = r.f64();
        segs[i].duration = r.f64();
        if (!r.ok) return false;
    }
    int histN = r.i32();
    if (histN < 0 || histN > 200000) return false;
    std::vector<Point> hist(histN);
    for (int i = 0; i < histN; ++i) {
        hist[i].t = r.f64(); hist[i].tc = r.f64(); hist[i].ts = r.f64();
        if (!r.ok) return false;
    }
    int m = r.i32();
    if (m != n + 1) return false;
    std::vector<double> H(m);
    for (int j = 0; j < m; ++j) { H[j] = r.f64(); if (!r.ok) return false; }
    if (r.p != r.end) return false;  // 严格校验尾部

    // 全部读取成功后再覆盖当前对象
    D_ = (validD(D) ? D : kDefaultD);
    e_.n = n;
    e_.dt = (dt > 0 ? dt : kDefaultDt);
    e_.dx = kHalfThickness / n;
    e_.h = kHeatTransfer;
    e_.w.assign(m, 0.0);
    e_.w[0] = e_.dx / 2.0;
    for (int j = 1; j < n; ++j) e_.w[j] = e_.dx;
    e_.w[n] = e_.dx / 2.0;
    e_.H = std::move(H);
    e_.T.resize(m);
    for (int j = 0; j < m; ++j) e_.T[j] = Engine::TofH(e_.H[j]);
    e_.t = t;
    e_.tM1 = tM1; e_.tM5 = tM5; e_.tM18 = tM18;
    e_.Hinv0 = Hinv0;
    e_.heatQ = heatQ;
    e_.lastHistT = hist.empty() ? -1.0 : hist.back().t;
    seg_ = std::move(segs);
    hist_ = std::move(hist);
    locked_ = (locked != 0);
    lockTime_ = lockTime;
    lockReason_ = reason;
    lastMessage_ = "已从持久化状态恢复批次";
    return true;
}

}  // namespace freeze

// ============================ C ABI 包装 ============================
using freeze::Batch;
using freeze::BatchState;
using freeze::TrialResult;

extern "C" {

FreezeBatch* freeze_new(double D, int grid_n) {
    return reinterpret_cast<FreezeBatch*>(new Batch(D, grid_n));
}

void freeze_free(FreezeBatch* b) {
    delete reinterpret_cast<Batch*>(b);
}

static void copyState(const Batch& b, FreezeState* out) {
    BatchState s = b.state();
    std::memset(out, 0, sizeof(*out));
    out->valid = 1;
    out->status = s.status;
    out->band_phase = s.bandPhase;
    out->error_code = s.errorCode;
    out->segment_count = static_cast<int>(s.segments.size());
    out->grid_n = s.gridN;
    out->D = s.D;
    out->t = s.t;
    out->center_temp = s.centerTemp;
    out->surface_temp = s.surfaceTemp;
    out->band_start = s.bandStart;
    out->band_end = s.bandEnd;
    out->band_duration = s.bandDuration;
    out->band_elapsed = s.bandElapsed;
    out->progress_temp = s.progressTemp;
    out->progress_time = s.progressTime;
    out->enthalpy_drop = s.enthalpyDrop;
    out->heat_removed = s.heatRemoved;
    out->energy_diff = s.energyDiff;
    out->lock_time = s.lockTime;
    std::strncpy(out->lock_reason, s.lockReason.c_str(), freeze::kMsgLen - 1);
    std::strncpy(out->message, s.message.c_str(), freeze::kMsgLen - 1);
}

int freeze_get_state(const FreezeBatch* b, FreezeState* out) {
    if (!b || !out) return -1;
    copyState(*reinterpret_cast<const Batch*>(b), out);
    return 0;
}

int freeze_set_D(FreezeBatch* b, double D, FreezeState* out) {
    if (!b) return -1;
    Batch* q = reinterpret_cast<Batch*>(b);
    std::string err;
    bool ok = q->setD(D, &err);
    if (out) {
        copyState(*q, out);
        if (!ok) {
            out->error_code = Batch::validD(D) ? 4 : 1;
            std::strncpy(out->message, err.c_str(), freeze::kMsgLen - 1);
        }
    }
    return ok ? 0 : (Batch::validD(D) ? 4 : 1);
}

int freeze_reset(FreezeBatch* b, double D) {
    if (!b) return -1;
    reinterpret_cast<Batch*>(b)->reset(D);
    return 0;
}

int freeze_apply(FreezeBatch* b, double air_temp, double duration,
                 FreezeState* out) {
    if (!b) return -1;
    Batch* q = reinterpret_cast<Batch*>(b);
    std::string err;
    bool ok = q->applySegment(air_temp, duration, &err);
    int rc = 0;
    if (!ok) {
        if (q->locked()) rc = 4;
        else if (!Batch::validD(q->state().D)) rc = 1;
        else if (!Batch::validSegment(air_temp, duration)) {
            // 区分风温 / 时长错误码
            std::string e1;
            if (!Batch::validSegment(air_temp, duration, &e1)) {
                if (!std::isfinite(air_temp) || air_temp < freeze::kRegTaMin ||
                    air_temp > freeze::kRegTaMax) rc = 2;
                else rc = 3;
            }
        }
    }
    if (out) {
        copyState(*q, out);
        if (!ok) {
            out->error_code = rc;
            std::strncpy(out->message, err.c_str(), freeze::kMsgLen - 1);
        }
    }
    return rc;
}

int freeze_trial(const FreezeBatch* b, double lo, double hi, FreezeTrial* out) {
    if (!b || !out) return -1;
    const Batch* q = reinterpret_cast<const Batch*>(b);
    TrialResult R = q->trial(lo, hi);
    std::memset(out, 0, sizeof(*out));
    out->found = R.found ? 1 : 0;
    out->error_code = R.errorCode;
    out->scan_count = std::min(static_cast<int>(R.scanTa.size()),
                               freeze::kScanMax);
    out->air_temp = R.airTemp;
    out->time_to_m18 = R.timeToM18;
    out->band_duration = R.bandDuration;
    out->band_start = R.bandStart;
    out->band_end = R.bandEnd;
    out->now_t = R.nowT;
    out->band_at_lo = R.bandAtLo;
    out->band_at_hi = R.bandAtHi;
    out->eval_seconds = R.evalSeconds;
    out->peak_rss_mb = R.peakRssMb;
    for (int i = 0; i < out->scan_count; ++i) {
        out->scan_ta[i] = R.scanTa[i];
        out->scan_band[i] = R.scanBand[i];
    }
    std::strncpy(out->message, R.message.c_str(), freeze::kMsgLen - 1);
    return 0;
}

int freeze_profile_count(const FreezeBatch* b) {
    if (!b) return -1;
    return reinterpret_cast<const Batch*>(b)->gridN() + 1;
}

int freeze_profile_copy(const FreezeBatch* b, double* T, double* H, int cap) {
    if (!b) return -1;
    const Batch* q = reinterpret_cast<const Batch*>(b);
    std::vector<double> tv = q->profileT();
    std::vector<double> hv = q->profileH();
    int n = std::min(static_cast<int>(tv.size()), cap);
    for (int i = 0; i < n; ++i) {
        if (T) T[i] = tv[i];
        if (H) H[i] = hv[i];
    }
    return n;
}

int freeze_history_count(const FreezeBatch* b) {
    if (!b) return -1;
    return static_cast<int>(reinterpret_cast<const Batch*>(b)->history().size());
}

int freeze_history_copy(const FreezeBatch* b, double* triples, int capTriples) {
    if (!b || !triples) return -1;
    const auto& h = reinterpret_cast<const Batch*>(b)->history();
    int n = std::min(static_cast<int>(h.size()), capTriples);
    for (int i = 0; i < n; ++i) {
        triples[3 * i + 0] = h[i].t;
        triples[3 * i + 1] = h[i].tc;
        triples[3 * i + 2] = h[i].ts;
    }
    return n;
}

int freeze_segment_count(const FreezeBatch* b) {
    if (!b) return -1;
    return static_cast<int>(reinterpret_cast<const Batch*>(b)->segments().size());
}

int freeze_segments_copy(const FreezeBatch* b, double* air, double* dur, int cap) {
    if (!b) return -1;
    const auto& s = reinterpret_cast<const Batch*>(b)->segments();
    int n = std::min(static_cast<int>(s.size()), cap);
    for (int i = 0; i < n; ++i) {
        if (air) air[i] = s[i].airTemp;
        if (dur) dur[i] = s[i].duration;
    }
    return n;
}

int freeze_trace_copy(const FreezeBatch* b, double air_temp, double max_extra,
                      double* triples, int capTriples) {
    if (!b || !triples) return -1;
    std::vector<freeze::Point> tr =
        reinterpret_cast<const Batch*>(b)->trace(air_temp, max_extra);
    int n = std::min(static_cast<int>(tr.size()), capTriples);
    for (int i = 0; i < n; ++i) {
        triples[3 * i + 0] = tr[i].t;
        triples[3 * i + 1] = tr[i].tc;
        triples[3 * i + 2] = tr[i].ts;
    }
    return n;
}

int freeze_serialize(const FreezeBatch* b, char* buf, int cap) {
    if (!b) return -1;
    std::string blob = reinterpret_cast<const Batch*>(b)->serialize();
    if (!buf || cap <= 0) return static_cast<int>(blob.size());
    if (static_cast<int>(blob.size()) > cap) return -1;
    std::memcpy(buf, blob.data(), blob.size());
    return static_cast<int>(blob.size());
}

int freeze_deserialize(FreezeBatch* b, const char* data, int len) {
    if (!b || !data || len <= 0) return -1;
    std::string blob(data, static_cast<size_t>(len));
    return reinterpret_cast<Batch*>(b)->loadBlob(blob) ? 0 : -2;
}

const char* freeze_version(void) { return "freeze-core 1.0.0"; }

}  // extern "C"

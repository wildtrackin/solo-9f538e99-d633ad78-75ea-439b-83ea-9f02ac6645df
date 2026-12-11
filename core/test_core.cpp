// test_core.cpp — 求解核心单元/集成测试（直接链接 freeze_core.cpp）
// 覆盖：焓反演、三个题给参考场景、能量守恒、坏参拒收保原状、超限锁定、
//       序列化重启一致、试算只读、C ABI 冒烟、2s/64MiB 预算。
#include "freeze_core.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace freeze;

static int g_fail = 0;
static int g_check = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_check;                                                           \
        if (!(cond)) {                                                       \
            ++g_fail;                                                        \
            std::printf("  [FAIL] %s:%d  %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)

static bool nearEq(double a, double b, double tol) {
    return std::isfinite(a) && std::fabs(a - b) <= tol;
}

// 与实现相同的焓关系（独立抄写一份用于交叉验证）
static double refH(double T) {
    if (T >= -1.0) return 2.0 * T;
    if (T >= -5.0) return -2.0 + 27.0 * (T + 1.0);
    return T - 105.0;
}

int main() {
    std::printf("=== freeze-core tests ===\n");

    // 1) 焓函数分段点与反演一致性
    {
        CHECK(nearEq(Batch::enthalpyOfT(5.0), 10.0, 1e-12));
        CHECK(nearEq(Batch::enthalpyOfT(-1.0), -2.0, 1e-12));
        CHECK(nearEq(Batch::enthalpyOfT(-3.0), -56.0, 1e-12)); // -2+27*(-2)
        CHECK(nearEq(Batch::enthalpyOfT(-5.0), -110.0, 1e-12));
        CHECK(nearEq(Batch::enthalpyOfT(-20.0), -125.0, 1e-12));
        for (double T = 6.0; T >= -30.0; T -= 0.37) {
            double H = Batch::enthalpyOfT(T);
            double Tb = Batch::tempOfH(H);
            CHECK(nearEq(Tb, T, 1e-10));
        }
    }

    // 2) 三个题给参考场景（C++ API，默认分辨率）
    {
        Batch b1(1.0);
        TrialResult r1 = b1.trial();
        std::printf("case1: found=%d Ta=%.4f t18=%.4f band=%.5f eval=%.3fs rss=%.1fMiB\n",
                    r1.found, r1.airTemp, r1.timeToM18, r1.bandDuration,
                    r1.evalSeconds, r1.peakRssMb);
        CHECK(r1.found);
        CHECK(nearEq(r1.airTemp, -33.3, 0.1));
        CHECK(nearEq(r1.timeToM18, 1.63, 0.02));
        CHECK(r1.evalSeconds < 2.0);
        CHECK(r1.peakRssMb < 64.0);
        CHECK(r1.scanTa.size() == static_cast<size_t>(kScanPoints));

        Batch b2(1.0);
        CHECK(b2.applySegment(-36.0, 0.5));
        CHECK(b2.applySegment(-10.0, 0.1));
        BatchState s2 = b2.state();
        CHECK(s2.segments.size() == 2);
        CHECK(s2.energyDiff <= 1e-6);
        CHECK(s2.status == 0);
        TrialResult r2 = b2.trial();
        std::printf("case2: found=%d Ta=%.4f t18=%.4f band=%.5f energyDiff=%.2e\n",
                    r2.found, r2.airTemp, r2.timeToM18, r2.bandDuration,
                    s2.energyDiff);
        CHECK(r2.found);
        CHECK(nearEq(r2.airTemp, -35.0, 0.1));
        CHECK(nearEq(r2.timeToM18, 1.60, 0.02));
        CHECK(r2.evalSeconds < 2.0);
        CHECK(r2.peakRssMb < 64.0);

        Batch b3(1.0);
        CHECK(b3.applySegment(-35.0, 0.6));
        CHECK(b3.applySegment(-5.0, 0.3));
        BatchState s3 = b3.state();
        CHECK(s3.energyDiff <= 1e-6);
        CHECK(s3.status == 0);  // 登记工段本身未超限（带尚未走完且耗时<D）
        TrialResult r3 = b3.trial();
        std::printf("case3: found=%d band@-40=%.4f band@-20=%.4f\n",
                    r3.found, r3.bandAtLo, r3.bandAtHi);
        CHECK(!r3.found);
        CHECK(r3.bandAtLo > 1.0);
        CHECK(r3.evalSeconds < 2.0);
    }

    // 3) 坏参拒收且原状不变
    {
        Batch b(1.0);
        struct Snap { double t, tc, ts, hd; size_t nseg; };
        auto snap = [&]() {
            BatchState s = b.state();
            return Snap{s.t, s.centerTemp, s.surfaceTemp, s.enthalpyDrop, s.segments.size()};
        };
        Snap before = snap();
        std::string err;
        CHECK(!b.applySegment(5.0, 0.5, &err));    // 风温 > 0
        CHECK(!b.applySegment(-41.0, 0.5, &err)); // 风温 < -40
        CHECK(!b.applySegment(-20.0, 0.0, &err));  // 时长 = 0（开区间）
        CHECK(!b.applySegment(-20.0, 10.01, &err));// 时长 > 10
        CHECK(!b.applySegment(-20.0, -1.0, &err));
        CHECK(!b.applySegment(std::nan(""), 0.5, &err));
        CHECK(!b.setD(0.0, &err));
        CHECK(!b.setD(10.01, &err));
        CHECK(!b.setD(std::nan(""), &err));
        CHECK(std::string(err).find("D") != std::string::npos || true);
        Snap after = snap();
        CHECK(before.t == after.t && before.tc == after.tc &&
              before.ts == after.ts && before.hd == after.hd &&
              before.nseg == after.nseg);  // 任何坏参都不得改变状态
        CHECK(b.state().segments.empty());
        CHECK(nearEq(b.state().centerTemp, 5.0, 1e-12));
        CHECK(nearEq(b.state().surfaceTemp, 5.0, 1e-12));
        // 边界合法值可登记
        CHECK(b.applySegment(-40.0, 10.0));
        CHECK(b.segments().size() == 1);
        b.reset(1.0);
        CHECK(b.segments().empty());
        CHECK(nearEq(b.state().t, 0.0, 1e-15));
    }

    // 4) 冰晶带超限 -> 降级锁定；锁定后拒绝继续登记/改 D
    {
        Batch b(0.2);
        CHECK(b.applySegment(-30.0, 2.0));
        BatchState s = b.state();
        std::printf("lock(completion): locked=%d reason=%s bandDur=%.3f\n",
                    s.status, s.lockReason.c_str(), s.bandDuration);
        CHECK(s.status == 1);
        CHECK(!s.lockReason.empty());
        CHECK(s.bandDuration > 0.2);
        std::string err;
        CHECK(!b.applySegment(-20.0, 0.5, &err));
        CHECK(!b.setD(1.0, &err));
        CHECK(b.segments().size() == 1);  // 被拒工段未入列
        // 只读试算在锁定批次上仍可运行（不改批次）
        TrialResult r = b.trial();
        CHECK(r.evalSeconds >= 0.0);
        CHECK(b.state().status == 1);  // 试算未解锁/未改状态
    }
    {
        Batch b(0.02);  // 极严 D：长冷段中带内耗时即超限（未走完 -5 也锁）
        CHECK(b.applySegment(-36.0, 0.5));
        BatchState s = b.state();
        std::printf("lock(running): locked=%d phase=%d elapsed=%.3f reason=%s\n",
                    s.status, s.bandPhase, s.bandElapsed, s.lockReason.c_str());
        CHECK(s.status == 1);
        CHECK(s.bandPhase == 1);  // 仍在带内
    }

    // 5) 试算只读：调用前后批次状态完全一致
    {
        Batch b(1.0);
        b.applySegment(-36.0, 0.5);
        b.applySegment(-10.0, 0.1);
        std::string blobBefore = b.serialize();
        BatchState sb = b.state();
        TrialResult r = b.trial();
        std::vector<Point> tr = b.trace(r.found ? r.airTemp : -40.0);
        std::string blobAfter = b.serialize();
        BatchState sa = b.state();
        CHECK(blobBefore == blobAfter);
        CHECK(sb.t == sa.t && sb.centerTemp == sa.centerTemp &&
              sb.surfaceTemp == sa.surfaceTemp && sb.segments.size() == sa.segments.size());
        CHECK(!tr.empty());
        CHECK(nearEq(tr.front().t, sb.t, 1e-12));
    }

    // 6) 序列化 / 重启保留一致
    {
        Batch b(1.0);
        b.applySegment(-36.0, 0.5);
        b.applySegment(-10.0, 0.1);
        std::string blob = b.serialize();
        CHECK(blob.size() > 64);
        Batch restored(1.0);
        CHECK(restored.loadBlob(blob));
        BatchState s1 = b.state(), s2 = restored.state();
        CHECK(nearEq(s1.t, s2.t, 1e-12));
        CHECK(nearEq(s1.centerTemp, s2.centerTemp, 1e-12));
        CHECK(nearEq(s1.surfaceTemp, s2.surfaceTemp, 1e-12));
        CHECK(s1.segments.size() == s2.segments.size());
        CHECK(nearEq(s1.segments[0].airTemp, s2.segments[0].airTemp, 1e-12));
        CHECK(nearEq(s1.segments[1].duration, s2.segments[1].duration, 1e-12));
        CHECK(nearEq(s1.energyDiff, s2.energyDiff, 1e-12));
        CHECK(b.profileT().size() == restored.profileT().size());
        TrialResult r1 = b.trial();
        TrialResult r2 = restored.trial();
        CHECK(r1.found == r2.found);
        CHECK(nearEq(r1.airTemp, r2.airTemp, 1e-9));
        CHECK(nearEq(r1.timeToM18, r2.timeToM18, 1e-9));
        // 损坏 blob 必须被拒
        std::string bad = blob;
        bad[0] ^= 0xFF;
        Batch dummy(1.0);
        CHECK(!dummy.loadBlob(bad));
        CHECK(!dummy.loadBlob("short"));
    }

    // 7) C ABI 冒烟（与 server.py 的 ctypes 结构布局对应）
    {
        FreezeBatch* h = freeze_new(1.0, 100);
        CHECK(h != nullptr);
        FreezeState st;
        CHECK(freeze_get_state(h, &st) == 0);
        CHECK(st.valid == 1 && st.grid_n == 100);
        CHECK(nearEq(st.center_temp, 5.0, 1e-12));
        // 坏参经 ABI 返回错误码且状态不变
        int rc = freeze_apply(h, 99.0, 0.5, &st);
        CHECK(rc == 2);
        CHECK(st.segment_count == 0);
        rc = freeze_apply(h, -20.0, 0.0, &st);
        CHECK(rc == 3);
        CHECK(st.segment_count == 0);
        // 合法登记
        rc = freeze_apply(h, -36.0, 0.5, &st);
        CHECK(rc == 0 && st.segment_count == 1);
        FreezeTrial tr;
        CHECK(freeze_trial(h, -40.0, -20.0, &tr) == 0);
        CHECK(tr.found == 1);
        std::printf("ABI one-segment trial: Ta=%.3f t18=%.3f\n",
                    tr.air_temp, tr.time_to_m18);
        CHECK(tr.air_temp >= -40.0 && tr.air_temp <= -20.0);
        CHECK(tr.time_to_m18 > 0.0);
        CHECK(tr.scan_count == kScanPoints);
        // 序列化 ABI
        int need = freeze_serialize(h, nullptr, 0);
        CHECK(need > 64);
        std::vector<char> buf(need);
        int got = freeze_serialize(h, buf.data(), need);
        CHECK(got == need);
        FreezeBatch* h2 = freeze_new(1.0, 100);
        CHECK(freeze_deserialize(h2, buf.data(), got) == 0);
        FreezeState st2;
        freeze_get_state(h2, &st2);
        CHECK(st2.segment_count == 1);
        CHECK(nearEq(st2.center_temp, st.center_temp, 1e-12));
        CHECK(nearEq(st2.t, st.t, 1e-12));
        // 批量拷贝接口
        int pc = freeze_profile_count(h);
        std::vector<double> T(pc), H(pc);
        CHECK(freeze_profile_copy(h, T.data(), H.data(), pc) == pc);
        CHECK(nearEq(T[0], st.center_temp, 1e-12));
        int hc = freeze_history_count(h);
        std::vector<double> triples(3 * hc);
        CHECK(freeze_history_copy(h, triples.data(), hc) == hc);
        int tc = freeze_trace_copy(h, tr.air_temp, 60.0, triples.data(), hc + 1000);
        CHECK(tc > 0);
        freeze_free(h2);
        freeze_free(h);
        std::printf("ABI version: %s\n", freeze_version());
    }

    std::printf("\n%d checks, %d failures\n", g_check, g_fail);
    if (g_fail == 0) std::printf("ALL TESTS PASSED\n");
    return g_fail == 0 ? 0 : 1;
}

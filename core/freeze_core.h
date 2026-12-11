// SPDX-License-Identifier: MIT
// freeze_core.h — 鱼排速冻试冻台求解核心（C++17 库 + C ABI）
//
// 物理模型（一维对称平板，整厚 1，取半厚 L=0.5 建模，中心为对称面，表面为对流边界）：
//   体积焓 H(T) 分段线性：
//     T >= -1        : H = 2*T
//     -5 <= T <= -1  : H = -2 + 27*(T + 1)   (= 27T + 25)
//     T <= -5        : H = T - 105
//   控制方程（焓形式）: dH/dt = k * d2T/dx2,  k = 1
//   表面边界(每面):     -k dT/dx|surface = h*(T_s - T_air),  h = 2
//   中心对称:           dT/dx|center = 0
//
// 冰晶带时长 D_band = 中心首次 <= -1 C 的时刻 到 中心首次 <= -5 C 的时刻 之差。
// 批次时间轴跨“已登记工段 + 试算延续”，试算只读、不改批次。
//
// 该头文件同时给出 C++ 类 freeze::Batch（供 cli / 单元测试链接）与 extern "C" ABI
// （供 Python ctypes 或其它语言加载 libfreeze_core.so）。

#ifndef FREEZE_CORE_H
#define FREEZE_CORE_H

#include <cstddef>
#include <cmath>
#include <string>
#include <vector>

namespace freeze {

constexpr double kFullThickness = 1.0;
constexpr double kHalfThickness = 0.5;   // 整厚 1 -> 半域 [0, 0.5]
constexpr double kConductivity = 1.0;    // 导热系数
constexpr double kHeatTransfer = 2.0;    // 每面热流系数: q = 2*(T_s - T_air)

constexpr double kDMinExclusive = 0.0;   // D in (0, 10]
constexpr double kDMax = 10.0;
constexpr double kRegTaMin = -40.0;      // 登记工段风温 ∈ [-40, 0]
constexpr double kRegTaMax = 0.0;
constexpr double kDurMinExclusive = 0.0; // 时长 ∈ (0, 10]
constexpr double kDurMax = 10.0;
constexpr double kTrialTaMin = -40.0;    // 试算恒定风温 ∈ [-40, -20]
constexpr double kTrialTaMax = -20.0;

constexpr int kDefaultGridN = 100;       // 半域网格区间数（节点数 n+1）
constexpr double kDefaultDt = 0.004;     // 隐式 Euler 基准步长（穿越区间自动 8 子步细化）
constexpr double kDefaultD = 1.0;        // 新建批次默认冰晶带上限（题给参考场景 D=1）
constexpr int kDefaultBisections = 28;   // 试算二分次数（区间宽度 20/2^28 ≈ 7e-8）
constexpr int kScanPoints = 17;          // 试算扫描曲线点数

constexpr int kMsgLen = 256;
constexpr int kScanMax = 48;

struct Segment {
    double airTemp = 0.0;   // 风温 ℃
    double duration = 0.0;  // 时长（与题给时间单位一致，“时”）
};

struct Point {
    double t = 0.0;
    double tc = 0.0;        // 中心温度
    double ts = 0.0;        // 表面温度
};

struct BatchState {
    double D = 1.0;
    int gridN = kDefaultGridN;
    int status = 0;                 // 0=正常 active, 1=降级锁定 locked
    int bandPhase = 0;             // 0=未进入冰晶带, 1=穿越中, 2=已完成
    int errorCode = 0;              // 最近一次操作错误码（0 无）
    double t = 0.0;
    double centerTemp = 5.0;
    double surfaceTemp = 5.0;
    double bandStart = -1.0;        // 中心首次 <= -1 的时刻；未发生为 -1
    double bandEnd = -1.0;          // 中心首次 <= -5 的时刻；未发生为 -1
    double bandDuration = -1.0;     // bandEnd-bandStart；未完成为 -1
    double bandElapsed = 0.0;       // 自 bandStart 起经过的时间
    double progressTemp = 0.0;      // 温度穿越进度 clamp((-1-Tc)/4,0,1)
    double progressTime = 0.0;     // 时间预算消耗 min(elapsedOrDuration / D, 1)
    double enthalpyDrop = 0.0;      // 累计焓降 H0 - H(t)（离散体积分，与散热量同口径）
    double heatRemoved = 0.0;       // 累计边界散热量（同一离散口径）
    double energyDiff = 0.0;        // |焓降 - 散热|
    double lockTime = -1.0;         // 触发锁定的时刻；未锁定 -1
    std::string lockReason;
    std::string message;
    std::vector<Segment> segments;
};

struct TrialResult {
    bool found = false;             // 是否存在满足 D 的最高风温
    int errorCode = 0;
    double airTemp = 0.0;           // 最优（最高）恒定风温
    double timeToM18 = -1.0;       // 该风温下中心首次 <= -18 的绝对批次时刻
    double bandDuration = -1.0;     // 最优解处的冰晶带时长
    double bandStart = -1.0;
    double bandEnd = -1.0;
    double nowT = 0.0;              // 已登记工段推进后的批次时刻
    double bandAtLo = std::nan(""); // lo=-40 处的带长（无解判据）
    double bandAtHi = std::nan(""); // hi=-20 处的带长
    double evalSeconds = 0.0;
    double peakRssMb = 0.0;
    std::vector<double> scanTa;     // 扫描曲线（从 hi 到 lo）
    std::vector<double> scanBand;
    std::string message;
};

// 单个批次（一条鱼排的完整状态）。线程安全由调用方/服务层加锁保证。
class Batch {
public:
    explicit Batch(double D = 1.0, int gridN = kDefaultGridN,
                   double dt = kDefaultDt);

    // ---- 参数校验（非法时返回 false 且不改变任何状态）----
    static bool validD(double D, std::string* err = nullptr);
    static bool validSegment(double ta, double dur, std::string* err = nullptr);
    static bool validTrialRange(double lo, double hi, std::string* err = nullptr);
    // 焓-温度分段关系（公开，供测试/外部核对）
    static double enthalpyOfT(double T);
    static double tempOfH(double H);

    bool setD(double D, std::string* err = nullptr);
    void reset(double D = 1.0);     // 回到全新批（初温 5℃，无工段）

    // 登记并推进一个已执行工段；非法参数拒收且原状不变；
    // 冰晶带超限会把批次置为降级锁定（工段本身仍按已执行事实完整推进）。
    bool applySegment(double airTemp, double duration, std::string* err = nullptr);

    // 只读试算：在 [lo,hi] 内求满足全程冰晶带时长 <= D 的最高恒定风温。
    // 不修改本批次。
    TrialResult trial(double lo = kTrialTaMin, double hi = kTrialTaMax,
                      int bisections = kDefaultBisections) const;

    // 以指定恒定风温从当前状态做延续模拟，返回采样轨迹（绝对时刻）。只读。
    std::vector<Point> trace(double airTemp, double maxExtraTime = 60.0) const;

    BatchState state() const;
    const std::vector<Segment>& segments() const { return seg_; }
    const std::vector<Point>& history() const { return hist_; }
    std::vector<double> profileT() const;   // 节点温度（中心->表面）
    std::vector<double> profileH() const;   // 节点体积焓
    int gridN() const { return e_.n; }
    double dt() const { return e_.dt; }
    bool locked() const { return locked_; }

    // 二进制持久化（本机字节序，自带魔数/版本），用于重启保留。
    std::string serialize() const;
    bool loadBlob(const std::string& blob);

private:
    struct Engine {
        int n = kDefaultGridN;
        double dx = kHalfThickness / kDefaultGridN;
        double dt = kDefaultDt;
        double h = kHeatTransfer;
        std::vector<double> w;      // 各节点控制体宽度（半域，单位面积口径）
        std::vector<double> H;      // 体积焓
        std::vector<double> T;      // 温度（由 H 反演）
        double t = 0.0;
        double tM1 = -1.0, tM5 = -1.0, tM18 = -1.0;
        double Hinv0 = 0.0;         // 初始焓积分
        double heatQ = 0.0;         // 累计边界散热（与隐式更新同口径）
        double lastHistT = -1.0;
        // Newton 热路径复用的 scratch 缓冲（避免每步分配）
        std::vector<double> sHw, sTc, sF, sSub, sDiag, sSup, sDelta, sRhs, sCp, sDp, sHbak;
        void initUniform(double T0, int n, double dt);
        static double HofT(double T);
        static double TofH(double H);
        void stepImplicit(double ta, double dtStep);  // 焓形式向后 Euler + Newton(三对角)
        void markCrossings(double t0, double tc0, double t1, double tc1);
        // 推进 duration；若 trackTrace 非空则追加采样点到该 vector（可为 &hist_）
        void advance(double ta, double duration, std::vector<Point>* outHist,
                     double sampleDt = 0.02);
        // 推进一个宏步（含穿越区间子步细化）
        void macroAdvance(double ta, double macro, std::vector<Point>* hist);
        // 推进到冰晶带完成（及可选的中心 -18℃）或 maxExtra 用尽
        void advanceUntil(double ta, double maxExtra, bool needM18,
                          std::vector<Point>* outHist, double sampleDt = 0.02);
        void pushHist(std::vector<Point>* outHist, bool force);
    };

    Engine e_;
    double D_ = kDefaultD;
    std::vector<Segment> seg_;
    std::vector<Point> hist_;
    bool locked_ = false;
    double lockTime_ = -1.0;
    std::string lockReason_;
    std::string lastMessage_;

    void evaluateLockAfterAdvance();
    void refreshDerived(BatchState& s) const;
    Batch cloneForTrial() const;
};

}  // namespace freeze

// ============================ C ABI（ctypes / 外部库） ============================
// 结构体布局需与 server/server.py 中的 ctypes Structure 保持一致。
#ifdef __cplusplus
extern "C" {
#endif

typedef struct FreezeBatch FreezeBatch;

typedef struct {
    int valid;                 // 结构是否已填充
    int status;                // 0 active / 1 locked
    int band_phase;            // 0/1/2
    int error_code;
    int segment_count;
    int grid_n;
    double D;
    double t;
    double center_temp;
    double surface_temp;
    double band_start;
    double band_end;
    double band_duration;
    double band_elapsed;
    double progress_temp;
    double progress_time;
    double enthalpy_drop;
    double heat_removed;
    double energy_diff;
    double lock_time;
    char lock_reason[freeze::kMsgLen];
    char message[freeze::kMsgLen];
} FreezeState;

typedef struct {
    int found;
    int error_code;
    int scan_count;
    double air_temp;
    double time_to_m18;
    double band_duration;
    double band_start;
    double band_end;
    double now_t;
    double band_at_lo;
    double band_at_hi;
    double eval_seconds;
    double peak_rss_mb;
    double scan_ta[freeze::kScanMax];
    double scan_band[freeze::kScanMax];
    char message[freeze::kMsgLen];
} FreezeTrial;

FreezeBatch* freeze_new(double D, int grid_n);
void freeze_free(FreezeBatch* b);

int freeze_get_state(const FreezeBatch* b, FreezeState* out);
int freeze_set_D(FreezeBatch* b, double D, FreezeState* out);
int freeze_reset(FreezeBatch* b, double D);
int freeze_apply(FreezeBatch* b, double air_temp, double duration, FreezeState* out);

// 只读试算；out 由调用方分配。返回 0 表示调用成功（是否有解看 out->found），
// 负值表示参数/调用错误。
int freeze_trial(const FreezeBatch* b, double lo, double hi, FreezeTrial* out);

int freeze_profile_count(const FreezeBatch* b);          // 返回节点数 n+1
int freeze_profile_copy(const FreezeBatch* b, double* T, double* H, int cap);
int freeze_history_count(const FreezeBatch* b);
// 写入交错三元组 [t0,tc0,ts0, t1,tc1,ts1, ...]，cap 为可容纳的三元组数
int freeze_history_copy(const FreezeBatch* b, double* triples, int capTriples);
int freeze_segment_count(const FreezeBatch* b);
int freeze_segments_copy(const FreezeBatch* b, double* air, double* dur, int cap);
// 延续轨迹（只读）：同样写入交错三元组
int freeze_trace_copy(const FreezeBatch* b, double air_temp, double max_extra,
                      double* triples, int capTriples);

// 持久化：buf 可为 NULL（返回所需字节数）；否则写入 cap 字节并返回实际长度，
// 缓冲不足返回 -1。
int freeze_serialize(const FreezeBatch* b, char* buf, int cap);
int freeze_deserialize(FreezeBatch* b, const char* data, int len);

const char* freeze_version(void);

#ifdef __cplusplus
}
#endif

#endif  // FREEZE_CORE_H

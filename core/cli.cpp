// cli.cpp — freeze-cli：求解核心的命令行/JSON 入口（链接 freeze_core）
//
// 用法:
//   freeze-cli version
//   freeze-cli case <1|2|3> [gridN] [dt]   运行题给三个参考场景并输出 JSON
//   freeze-cli trial < request.json         自定义请求（JSON 从 stdin）
//   freeze-cli selftest                     参考数值 + 预算自检（退出码反映成败）
//   freeze-cli converge                     网格/步长收敛表（开发验证用）
#include "freeze_core.h"
#include "json_min.hpp"

#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

using namespace freeze;
using jsonmin::Value;
using jsonmin::JNum;
using jsonmin::JBool;
using jsonmin::JStr;
using jsonmin::JArr;
using jsonmin::JObj;
using jsonmin::Parser;
using jsonmin::dump;

namespace {

Value stateJson(const BatchState& s) {
    Value o = JObj();
    o.obj["D"] = JNum(s.D);
    o.obj["gridN"] = JNum(s.gridN);
    o.obj["status"] = JNum(s.status);
    o.obj["locked"] = JBool(s.status != 0);
    o.obj["bandPhase"] = JNum(s.bandPhase);
    o.obj["t"] = JNum(s.t);
    o.obj["centerTemp"] = JNum(s.centerTemp);
    o.obj["surfaceTemp"] = JNum(s.surfaceTemp);
    o.obj["bandStart"] = JNum(s.bandStart);
    o.obj["bandEnd"] = JNum(s.bandEnd);
    o.obj["bandDuration"] = JNum(s.bandDuration);
    o.obj["bandElapsed"] = JNum(s.bandElapsed);
    o.obj["progressTemp"] = JNum(s.progressTemp);
    o.obj["progressTime"] = JNum(s.progressTime);
    o.obj["enthalpyDrop"] = JNum(s.enthalpyDrop);
    o.obj["heatRemoved"] = JNum(s.heatRemoved);
    o.obj["energyDiff"] = JNum(s.energyDiff);
    o.obj["lockTime"] = JNum(s.lockTime);
    o.obj["lockReason"] = JStr(s.lockReason);
    o.obj["message"] = JStr(s.message);
    Value segs = JArr();
    for (const auto& sg : s.segments) {
        Value a = JArr();
        a.arr.push_back(JNum(sg.airTemp));
        a.arr.push_back(JNum(sg.duration));
        segs.arr.push_back(std::move(a));
    }
    o.obj["segments"] = std::move(segs);
    return o;
}

Value trialJson(const TrialResult& R) {
    Value o = JObj();
    o.obj["found"] = JBool(R.found);
    o.obj["errorCode"] = JNum(R.errorCode);
    o.obj["airTemp"] = JNum(R.airTemp);
    o.obj["timeToM18"] = JNum(R.timeToM18);
    o.obj["bandDuration"] = JNum(R.bandDuration);
    o.obj["bandStart"] = JNum(R.bandStart);
    o.obj["bandEnd"] = JNum(R.bandEnd);
    o.obj["nowT"] = JNum(R.nowT);
    o.obj["bandAtLo"] = JNum(R.bandAtLo);
    o.obj["bandAtHi"] = JNum(R.bandAtHi);
    o.obj["evalSeconds"] = JNum(R.evalSeconds);
    o.obj["peakRssMb"] = JNum(R.peakRssMb);
    o.obj["message"] = JStr(R.message);
    Value scan = JArr();
    for (size_t i = 0; i < R.scanTa.size(); ++i) {
        Value p = JObj();
        p.obj["ta"] = JNum(R.scanTa[i]);
        p.obj["band"] = JNum(R.scanBand[i]);
        scan.arr.push_back(std::move(p));
    }
    o.obj["scan"] = std::move(scan);
    return o;
}

Value traceJson(const std::vector<Point>& tr) {
    Value a = JArr();
    for (const auto& p : tr) {
        Value row = JArr();
        row.arr.push_back(JNum(p.t));
        row.arr.push_back(JNum(p.tc));
        row.arr.push_back(JNum(p.ts));
        a.arr.push_back(std::move(row));
    }
    return a;
}

struct Request {
    double D = kDefaultD;
    int gridN = kDefaultGridN;
    double dt = kDefaultDt;
    double lo = kTrialTaMin;
    double hi = kTrialTaMax;
    std::vector<Segment> segs;
};

Request parseRequest(const Value& req) {
    Request r;
    if (req.has("D")) r.D = req.at("D").asNum(r.D);
    if (req.has("gridN")) r.gridN = static_cast<int>(req.at("gridN").asNum(r.gridN));
    if (req.has("dt")) r.dt = req.at("dt").asNum(r.dt);
    if (req.has("lo")) r.lo = req.at("lo").asNum(r.lo);
    if (req.has("hi")) r.hi = req.at("hi").asNum(r.hi);
    if (req.has("segments") && req.at("segments").isArr()) {
        for (const Value& s : req.at("segments").arr) {
            if (s.isArr() && s.arr.size() >= 2)
                r.segs.push_back({s.arr[0].asNum(), s.arr[1].asNum()});
        }
    }
    return r;
}

// 执行请求；失败时返回 ok=false 的 JSON
Value runRequest(const Request& r) {
    Value resp = JObj();
    resp.obj["coreVersion"] = JStr(freeze_version());
    Batch b(r.D, r.gridN, r.dt);
    for (const auto& sg : r.segs) {
        std::string err;
        if (!b.applySegment(sg.airTemp, sg.duration, &err)) {
            resp.obj["ok"] = JBool(false);
            resp.obj["error"] = JStr(err);
            resp.obj["state"] = stateJson(b.state());
            return resp;
        }
    }
    TrialResult R = b.trial(r.lo, r.hi);
    std::vector<Point> tr = b.trace(R.found ? R.airTemp : r.lo);

    Value reqJ = JObj();
    reqJ.obj["D"] = JNum(r.D);
    reqJ.obj["gridN"] = JNum(r.gridN);
    reqJ.obj["dt"] = JNum(r.dt);
    reqJ.obj["lo"] = JNum(r.lo);
    reqJ.obj["hi"] = JNum(r.hi);
    Value segJ = JArr();
    for (const auto& sg : r.segs) {
        Value a = JArr();
        a.arr.push_back(JNum(sg.airTemp));
        a.arr.push_back(JNum(sg.duration));
        segJ.arr.push_back(std::move(a));
    }
    reqJ.obj["segments"] = std::move(segJ);

    resp.obj["ok"] = JBool(true);
    resp.obj["request"] = std::move(reqJ);
    resp.obj["state"] = stateJson(b.state());
    resp.obj["trial"] = trialJson(R);
    resp.obj["trace"] = traceJson(tr);
    return resp;
}

Request referenceRequest(int which, int gridN, double dt) {
    Request r;
    r.D = 1.0;
    r.gridN = gridN;
    r.dt = dt;
    if (which == 1) {
        r.segs.clear();
    } else if (which == 2) {
        r.segs = {{-36.0, 0.5}, {-10.0, 0.1}};
    } else {
        r.segs = {{-35.0, 0.6}, {-5.0, 0.3}};
    }
    return r;
}

struct Expect {
    const char* name;
    bool found;
    double ta;      // 锚点
    double t18;
    double taTol;
    double tTol;
};

int runSelftest() {
    struct Case { int id; Expect ex; };
    std::vector<Case> cases = {
        {1, {"case1 新批 D=1", true, -33.3, 1.63, 0.1, 0.02}},
        {2, {"case2 登记(-36,0.5),(-10,0.1)", true, -35.0, 1.60, 0.1, 0.02}},
        {3, {"case3 登记(-35,0.6),(-5,0.3)", false, 0.0, -1.0, 0.0, 0.0}},
    };
    int failures = 0;
    std::cout << "=== freeze-core selftest (" << freeze_version() << ") ===\n";
    for (const auto& c : cases) {
        Request r = referenceRequest(c.id, kDefaultGridN, kDefaultDt);
        Batch b(r.D, r.gridN, r.dt);
        double maxEnergyDiff = 0.0;
        for (const auto& sg : r.segs) {
            std::string err;
            if (!b.applySegment(sg.airTemp, sg.duration, &err)) {
                std::cout << "[" << c.ex.name << "] 登记失败: " << err << "\n";
                ++failures;
                continue;
            }
            maxEnergyDiff = std::max(maxEnergyDiff, b.state().energyDiff);
        }
        TrialResult R = b.trial(r.lo, r.hi);
        bool pass = true;
        std::cout << "\n-- " << c.ex.name << " --\n";
        std::cout << std::fixed << std::setprecision(4)
                  << "  found=" << (R.found ? "true" : "false")
                  << "  Ta*=" << R.airTemp << "  t(-18)=" << R.timeToM18
                  << "  band=" << R.bandDuration
                  << "  band@-40=" << R.bandAtLo << "  band@-20=" << R.bandAtHi
                  << "\n  eval=" << R.evalSeconds << "s  rss=" << R.peakRssMb
                  << "MiB  energyDiff=" << maxEnergyDiff << "\n";
        if (c.ex.found) {
            double dTa = std::fabs(R.airTemp - c.ex.ta);
            double dT = std::fabs(R.timeToM18 - c.ex.t18);
            std::cout << "  锚点 Ta=" << c.ex.ta << " +/-" << c.ex.taTol
                      << " (偏差 " << dTa << ")；t18=" << c.ex.t18 << " +/-"
                      << c.ex.tTol << " (偏差 " << dT << ")\n";
            if (!R.found || dTa > c.ex.taTol || dT > c.ex.tTol) pass = false;
        } else {
            std::cout << "  期望无解；band@-40=" << R.bandAtLo
                      << " 应 > D=1\n";
            if (R.found || !(R.bandAtLo > 1.0)) pass = false;
        }
        if (R.evalSeconds >= 2.0) {
            std::cout << "  [FAIL] 试算耗时 " << R.evalSeconds << "s >= 2s\n";
            pass = false;
        }
        if (R.peakRssMb >= 64.0) {
            std::cout << "  [FAIL] 峰值 RSS " << R.peakRssMb << "MiB >= 64MiB\n";
            pass = false;
        }
        if (maxEnergyDiff > 1e-6) {
            std::cout << "  [FAIL] 能量差 " << maxEnergyDiff << " > 1e-6\n";
            pass = false;
        }
        std::cout << "  => " << (pass ? "PASS" : "FAIL") << "\n";
        if (!pass) ++failures;
    }
    std::cout << "\n" << (failures == 0 ? "ALL SELFTESTS PASSED"
                                        : "SELFTEST FAILURES: " + std::to_string(failures))
              << "\n";
    return failures == 0 ? 0 : 1;
}

int runConverge() {
    std::cout << "gridN dt    case   Ta*        t18      band(Ta*)  eval_s\n";
    for (int gn : {60, 100, 160, 240, 320}) {
        for (double dt : {0.004, 0.002, 0.001}) {
            for (int id : {1, 2, 3}) {
                Request r = referenceRequest(id, gn, dt);
                Batch b(r.D, r.gridN, r.dt);
                for (const auto& sg : r.segs) b.applySegment(sg.airTemp, sg.duration);
                TrialResult R = b.trial(r.lo, r.hi, 30);
                std::cout << std::setw(5) << gn << " " << std::setw(5) << dt << "  "
                          << "c" << id << "  ";
                if (R.found) {
                    std::cout << std::fixed << std::setprecision(4)
                              << std::setw(9) << R.airTemp << " "
                              << std::setw(8) << R.timeToM18 << " "
                              << std::setw(10) << R.bandDuration << "  "
                              << std::setprecision(3) << R.evalSeconds << "\n";
                } else {
                    std::cout << "  no-sol  band@-40=" << std::setprecision(4)
                              << R.bandAtLo << "  " << std::setprecision(3)
                              << R.evalSeconds << "s\n";
                }
            }
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string cmd = argc > 1 ? argv[1] : "help";
    if (cmd == "version") {
        std::cout << freeze_version() << "\n";
        return 0;
    }
    if (cmd == "selftest") return runSelftest();
    if (cmd == "converge") return runConverge();
    if (cmd == "case") {
        if (argc < 3) { std::cerr << "usage: freeze-cli case <1|2|3> [gridN] [dt]\n"; return 2; }
        int id = std::atoi(argv[2]);
        int gn = argc > 3 ? std::atoi(argv[3]) : kDefaultGridN;
        double dt = argc > 4 ? std::atof(argv[4]) : kDefaultDt;
        if (id < 1 || id > 3) { std::cerr << "case must be 1,2,3\n"; return 2; }
        Request r = referenceRequest(id, gn > 0 ? gn : kDefaultGridN,
                                     dt > 0 ? dt : kDefaultDt);
        Value resp = runRequest(r);
        std::cout << dump(resp) << "\n";
        return resp.at("ok").asBool() ? 0 : 1;
    }
    if (cmd == "trial") {
        std::ostringstream ss;
        ss << std::cin.rdbuf();
        Value req;
        Parser parser(ss.str());
        if (!parser.parse(req) || !req.isObj()) {
            std::cerr << "invalid JSON request on stdin\n";
            return 2;
        }
        Request r = parseRequest(req);
        Value resp = runRequest(r);
        std::cout << dump(resp) << "\n";
        return resp.at("ok").asBool() ? 0 : 1;
    }
    std::cout << "freeze-cli — 鱼排速冻试冻台核心\n"
              << "  version\n  selftest\n  converge\n"
              << "  case <1|2|3> [gridN] [dt]\n"
              << "  trial   (JSON request from stdin)\n";
    return 0;
}

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
鱼排速冻试冻台 —— 验收脚本（仅 Python 标准库）。

两种模式可单独或组合使用：
  python3 scripts/acceptance.py --cli core/build/freeze-cli
      通过 C++ CLI 的 JSON 协议运行题给三个参考场景，校验数值容差、
      能量守恒、2s/64MiB 预算（直接验证 C++ 求解核心交付物）。
  python3 scripts/acceptance.py --url http://127.0.0.1:8080
      对正在运行的试冻台 Web 服务做端到端 API 验收：
      参考场景、坏参拒收保原状、能量台账、超限锁定、试算只读。

退出码：0 全部通过；1 存在失败；2 用法/环境错误。
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
import urllib.error
import urllib.request

TA_TOL = 0.1      # 题给：风温 ±0.1
T_TOL = 0.02     # 题给：时刻 ±0.02
ENERGY_TOL = 1e-6
TIME_LIMIT_S = 2.0
RSS_LIMIT_MB = 64.0

REF_CASES = {
    1: {"anchor_ta": -33.3, "anchor_t18": 1.63, "found": True,
        "segments": []},
    2: {"anchor_ta": -35.0, "anchor_t18": 1.60, "found": True,
        "segments": [[-36.0, 0.5], [-10.0, 0.1]]},
    3: {"anchor_ta": None, "anchor_t18": None, "found": False,
        "segments": [[-35.0, 0.6], [-5.0, 0.3]]},
}


class Report:
    def __init__(self) -> None:
        self.checks = 0
        self.failures: list[str] = []
        self.lines: list[str] = []

    def check(self, cond: bool, name: str, detail: str = "") -> bool:
        self.checks += 1
        tag = "PASS" if cond else "FAIL"
        line = f"[{tag}] {name}" + (f" — {detail}" if detail else "")
        self.lines.append(line)
        print(line, flush=True)
        if not cond:
            self.failures.append(name + (f" ({detail})" if detail else ""))
        return cond

    def section(self, title: str) -> None:
        print(f"\n===== {title} =====", flush=True)
        self.lines.append(f"\n===== {title} =====")

    def summary(self) -> int:
        print(f"\n合计 {self.checks} 项检查，{len(self.failures)} 项失败。", flush=True)
        return 1 if self.failures else 0


# ---------------------------------------------------------------------------
# CLI 模式
# ---------------------------------------------------------------------------
def run_cli(cli_path: str, rep: Report) -> int:
    rep.section(f"C++ 核心 CLI 验收：{cli_path}")
    try:
        ver = subprocess.run([cli_path, "version"], capture_output=True, text=True,
                             timeout=10)
        rep.check(ver.returncode == 0 and "freeze-core" in ver.stdout,
                  "CLI 可执行/版本", ver.stdout.strip())
    except Exception as e:  # noqa: BLE001
        rep.check(False, "CLI 可执行", repr(e))
        return rep.summary()

    for cid, ref in REF_CASES.items():
        rep.section(f"参考场景 case{cid}")
        t0 = time.perf_counter()
        proc = subprocess.run([cli_path, "case", str(cid)],
                              capture_output=True, text=True, timeout=30)
        wall = time.perf_counter() - t0
        if proc.returncode not in (0, 1) or not proc.stdout.strip():
            rep.check(False, f"case{cid} CLI 运行", f"rc={proc.returncode} stderr={proc.stderr[:200]}")
            continue
        try:
            d = json.loads(proc.stdout)
        except json.JSONDecodeError as e:
            rep.check(False, f"case{cid} JSON 解析", str(e))
            continue
        rep.check(d.get("ok") is True, f"case{cid} ok=true", d.get("error", ""))
        T = d.get("trial", {})
        st = d.get("state", {})
        rep.check(T.get("found") == ref["found"], f"case{cid} 有解性",
                  f"found={T.get('found')} expect={ref['found']}")
        rep.check(isinstance(d.get("trace"), list) and len(d["trace"]) > 10,
                  f"case{cid} 试算轨迹非空", f"points={len(d.get('trace', []))}")
        rep.check(len(T.get("scan", [])) >= 10, f"case{cid} 扫描曲线",
                  f"points={len(T.get('scan', []))}")
        ed = (st.get("energy") or {}).get("diff", 0.0)
        rep.check(ed <= ENERGY_TOL, f"case{cid} 能量差 ≤ 1e-6", f"diff={ed:.3e}")
        rep.check(T.get("evalSeconds", 99) < TIME_LIMIT_S,
                  f"case{cid} 核心试算 < 2s", f"eval={T.get('evalSeconds'):.3f}s wall={wall:.3f}s")
        rep.check(T.get("peakRssMb", 999) < RSS_LIMIT_MB,
                  f"case{cid} 峰值 RSS < 64MiB", f"rss={T.get('peakRssMb'):.1f}MiB")
        if ref["found"]:
            ta = T.get("airTemp"); t18 = T.get("timeToM18")
            rep.check(abs(ta - ref["anchor_ta"]) <= TA_TOL,
                      f"case{cid} 最高风温 ≈ {ref['anchor_ta']}±0.1",
                      f"got={ta:.4f} dev={abs(ta-ref['anchor_ta']):.4f}")
            rep.check(abs(t18 - ref["anchor_t18"]) <= T_TOL,
                      f"case{cid} 中心-18℃时刻 ≈ {ref['anchor_t18']}±0.02",
                      f"got={t18:.4f} dev={abs(t18-ref['anchor_t18']):.4f}")
            rep.check(abs(T.get("bandDuration", 0) - 1.0) <= 0.02,
                      f"case{cid} 最优解处带长≈D=1", f"band={T.get('bandDuration'):.5f}")
        else:
            rep.check(T.get("bandAtLo", 0) > 1.0,
                      f"case{cid} 最冷端 -40 仍超 D", f"band@-40={T.get('bandAtLo'):.4f}")
    return rep.summary()


# ---------------------------------------------------------------------------
# HTTP 模式
# ---------------------------------------------------------------------------
class Client:
    def __init__(self, base: str) -> None:
        self.base = base.rstrip("/")

    def call(self, method: str, path: str, body: dict | None = None,
             timeout: float = 30.0):
        data = json.dumps(body or {}).encode("utf-8")
        req = urllib.request.Request(self.base + path, data=data, method=method,
                                     headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return resp.status, json.loads(resp.read().decode("utf-8"))
        except urllib.error.HTTPError as e:
            try:
                return e.code, json.loads(e.read().decode("utf-8"))
            except Exception:  # noqa: BLE001
                return e.code, {}
        except Exception as e:  # noqa: BLE001
            return 0, {"_transport_error": repr(e)}

    def get(self, path):
        return self.call("GET", path)

    def post(self, path, body=None):
        return self.call("POST", path, body)


def http_suite(base: str, rep: Report) -> int:
    rep.section(f"Web API 端到端验收：{base}")
    c = Client(base)

    status, h = c.get("/api/health")
    rep.check(status == 200 and h.get("ok") and "freeze-core" in h.get("version", ""),
              "GET /api/health", f"status={status} version={h.get('version')}")

    def reset(D=1.0):
        return c.post("/api/reset", {"D": D})

    def trial():
        t0 = time.perf_counter()
        st, d = c.post("/api/trial", {})
        return st, d, time.perf_counter() - t0

    def register(ta, dur):
        return c.post("/api/segments", {"airTemp": ta, "duration": dur})

    # --- 场景 1：新批 D=1 ---
    st, d = reset(1.0)
    rep.check(st == 200 and d.get("ok"), "POST /api/reset D=1")
    s = d["state"]
    rep.check(abs(s["centerTemp"] - 5.0) < 1e-9 and abs(s["surfaceTemp"] - 5.0) < 1e-9,
              "新批初温 5℃", f"Tc={s['centerTemp']}")
    rep.check(len(s["segments"]) == 0 and s["time"] == 0.0, "新批无工段、时刻 0")

    st, d, wall = trial()
    T = d.get("trial", {})
    rep.check(st == 200 and d.get("ok") and T.get("found"), "场景1 试算有解",
              f"status={st} found={T.get('found')}")
    rep.check(abs(T.get("airTemp", 0) - (-33.3)) <= TA_TOL, "场景1 风温 -33.3±0.1",
              f"got={T.get('airTemp'):.4f}")
    rep.check(abs(T.get("timeToM18", 0) - 1.63) <= T_TOL, "场景1 时刻 1.63±0.02",
              f"got={T.get('timeToM18'):.4f} wall={wall:.2f}s")
    rep.check(T.get("evalSeconds", 99) < TIME_LIMIT_S, "场景1 试算核心耗时<2s",
              f"eval={T.get('evalSeconds'):.3f}s httpWall={wall:.3f}s")
    rep.check(T.get("peakRssMb", 999) < RSS_LIMIT_MB, "场景1 RSS<64MiB",
              f"{T.get('peakRssMb'):.1f}MiB")
    rep.check(len(T.get("trace", [])) > 10, "场景1 返回试算轨迹")

    # 试算不改批次
    st, before = c.get("/api/state")
    st2, after_trial, _ = trial()
    st3, after = c.get("/api/state")
    b, a = before["state"], after["state"]
    rep.check(b["time"] == a["time"] and b["centerTemp"] == a["centerTemp"] and
              len(b["segments"]) == len(a["segments"]) and
              b["history"] == a["history"],
              "试算只读：批次状态逐字段不变")

    # --- 场景 2：登记两段后 ---
    reset(1.0)
    st, d = register(-36.0, 0.5)
    rep.check(st == 200 and d.get("ok"), "登记 (-36, 0.5)",
              d.get("error", ""))
    st, d = register(-10.0, 0.1)
    rep.check(st == 200 and d.get("ok"), "登记 (-10, 0.1)", d.get("error", ""))
    s = d["state"]
    rep.check(len(s["segments"]) == 2, "工段数=2")
    rep.check(s["energy"]["diff"] <= ENERGY_TOL, "场景2 能量差≤1e-6",
              f"diff={s['energy']['diff']:.3e}")
    rep.check(s["locked"] is False, "场景2 未锁定", s.get("lockReason", ""))
    st, d, wall = trial()
    T = d.get("trial", {})
    rep.check(T.get("found"), "场景2 试算有解")
    rep.check(abs(T.get("airTemp", 0) - (-35.0)) <= TA_TOL, "场景2 风温 -35.0±0.1",
              f"got={T.get('airTemp'):.4f}")
    rep.check(abs(T.get("timeToM18", 0) - 1.60) <= T_TOL, "场景2 时刻 1.60±0.02",
              f"got={T.get('timeToM18'):.4f}")
    rep.check(T.get("evalSeconds", 99) < TIME_LIMIT_S, "场景2 试算耗时<2s",
              f"eval={T.get('evalSeconds'):.3f}s")

    # --- 坏参拒收保原状 ---
    st, d = register(5.0, 0.5)
    rep.check(st == 400 and d.get("code") == 2, "坏风温(>0) 拒收 code=2",
              f"http={st} code={d.get('code')}")
    st, d = register(-41.0, 0.5)
    rep.check(st == 400 and d.get("code") == 2, "坏风温(<-40) 拒收 code=2")
    st, d = register(-20.0, 0.0)
    rep.check(st == 400 and d.get("code") == 3, "坏时长(=0) 拒收 code=3")
    st, d = register(-20.0, 10.01)
    rep.check(st == 400 and d.get("code") == 3, "坏时长(>10) 拒收 code=3")
    st, d = c.post("/api/config", {"D": 0.0})
    rep.check(st == 400, "坏 D=0 拒收", f"http={st}")
    st, d = c.post("/api/config", {"D": 11})
    rep.check(st == 400, "坏 D=11 拒收")
    st, cur = c.get("/api/state")
    s = cur["state"]
    rep.check(len(s["segments"]) == 2 and abs(s["time"] - 0.6) < 1e-9,
              "坏参后批次原状保留（2 段、t=0.6）", f"nseg={len(s['segments'])} t={s['time']}")
    rep.check(abs(s["D"] - 1.0) < 1e-12, "坏 D 后 D 仍为 1")

    # --- 场景 3：登记后无解 ---
    reset(1.0)
    register(-35.0, 0.6)
    st, d = register(-5.0, 0.3)
    s = d["state"]
    rep.check(s["energy"]["diff"] <= ENERGY_TOL, "场景3 能量差≤1e-6",
              f"diff={s['energy']['diff']:.3e}")
    rep.check(s["locked"] is False, "场景3 登记后未锁定（留给试算判定无解）")
    st, d, wall = trial()
    T = d.get("trial", {})
    rep.check(st == 200 and T.get("found") is False, "场景3 无解",
              f"found={T.get('found')}")
    rep.check(T.get("bandAtLo", 0) > 1.0, "场景3 -40℃ 带长>1",
              f"band@-40={T.get('bandAtLo'):.4f}")
    rep.check(T.get("evalSeconds", 99) < TIME_LIMIT_S, "场景3 试算耗时<2s")
    # 试算后批次仍停留在两段状态
    st, cur = c.get("/api/state")
    rep.check(len(cur["state"]["segments"]) == 2, "场景3 试算未登记任何工段")

    # --- 锁定流程 ---
    reset(0.2)
    st, d = register(-30.0, 2.0)
    s = d.get("state", {})
    rep.check(st == 200 and s.get("locked") is True, "超限工段推进后降级锁定",
              f"http={st} locked={s.get('locked')} reason={s.get('lockReason', '')[:60]}")
    rep.check(s.get("band", {}).get("duration", 0) > 0.2, "锁定原因确为带长超 D")
    st, d = register(-20.0, 0.5)
    rep.check(st == 409 and d.get("code") == 4, "锁定后登记被拒 409/code=4",
              f"http={st} code={d.get('code')}")
    st, d = c.post("/api/config", {"D": 1.0})
    rep.check(st == 409 and d.get("code") == 4, "锁定后改 D 被拒")
    st, cur = c.get("/api/state")
    rep.check(len(cur["state"]["segments"]) == 1 and cur["state"]["locked"],
              "锁定批次状态保持（仅 1 段）")
    # 锁定后只读试算仍可用
    st, d, _wall = trial()
    rep.check(st == 200 and "trial" in d, "锁定批次仍可只读试算")

    # --- 持久化标记批次（供 verify.sh 重启校验）---
    reset(1.0)
    st, d = register(-31.5, 0.7)
    rep.check(st == 200 and d.get("ok"), "写入持久化标记工段 (-31.5,0.7)")
    return rep.summary()


def main() -> int:
    ap = argparse.ArgumentParser(description="鱼排速冻试冻台验收脚本")
    ap.add_argument("--cli", help="freeze-cli 可执行路径（CLI 核心模式）")
    ap.add_argument("--url", help="试冻台服务地址（HTTP 模式）")
    ap.add_argument("--report", help="把完整报告写入该文件")
    args = ap.parse_args()
    if not args.cli and not args.url:
        ap.error("至少指定 --cli 或 --url 之一")

    rep = Report()
    rc = 0
    if args.cli:
        rc |= run_cli(args.cli, rep)
    if args.url:
        try:
            rc |= http_suite(args.url, rep)
        except Exception as e:  # noqa: BLE001
            import traceback
            traceback.print_exc()
            rep.check(False, "HTTP 套件执行异常", repr(e))
            rc |= 1

    if args.report:
        with open(args.report, "w", encoding="utf-8") as f:
            f.write("\n".join(rep.lines) + "\n")
        print(f"\n报告已写入 {args.report}", flush=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())

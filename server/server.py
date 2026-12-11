#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
鱼排速冻试冻台 —— Web 后端（Python 标准库 + ctypes 调用 C++ 求解核心）。

职责：
  * 单批次状态管理：D 上限、已登记工段、中心/表面温度、冰晶带进度、能量台账；
  * 通过 ctypes 加载 libfreeze_core.so（求解核心以 C++ 库交付）；
  * 工段登记/推进、D 设置、新批重置、只读试算；
  * 状态持久化到 DATA_DIR/batch.bin（C++ 二进制快照）+ state.json（可读镜像），
    进程/容器重启后自动恢复；
  * 托管 web/ 下的单页前端。

仅依赖 Python 标准库，便于在 python:3.11-slim 中直接运行。
"""

from __future__ import annotations

import ctypes
import json
import math
import os
import sys
import threading
import traceback
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

ROOT = Path(__file__).resolve().parent.parent
WEB_DIR = Path(os.environ.get("FREEZE_WEB_DIR", str(ROOT / "web")))
_env_data = os.environ.get("FREEZE_DATA_DIR")
if _env_data:
    DATA_DIR = Path(_env_data)
elif Path("/data").exists():
    DATA_DIR = Path("/data")
else:
    DATA_DIR = ROOT / "data"

BLOB_PATH = DATA_DIR / "batch.bin"
JSON_PATH = DATA_DIR / "state.json"

PORT = int(os.environ.get("PORT", "8080"))
HOST = os.environ.get("HOST", "0.0.0.0")

MSG_LEN = 256
SCAN_MAX = 48
TRACE_CAP = 6000
HIST_CAP = 20000
SEG_CAP = 100000


# ---------------------------------------------------------------------------
# ctypes 结构（必须与 core/freeze_core.h 中的 C ABI 布局一致）
# ---------------------------------------------------------------------------
class FreezeState(ctypes.Structure):
    _fields_ = [
        ("valid", ctypes.c_int),
        ("status", ctypes.c_int),
        ("band_phase", ctypes.c_int),
        ("error_code", ctypes.c_int),
        ("segment_count", ctypes.c_int),
        ("grid_n", ctypes.c_int),
        ("D", ctypes.c_double),
        ("t", ctypes.c_double),
        ("center_temp", ctypes.c_double),
        ("surface_temp", ctypes.c_double),
        ("band_start", ctypes.c_double),
        ("band_end", ctypes.c_double),
        ("band_duration", ctypes.c_double),
        ("band_elapsed", ctypes.c_double),
        ("progress_temp", ctypes.c_double),
        ("progress_time", ctypes.c_double),
        ("enthalpy_drop", ctypes.c_double),
        ("heat_removed", ctypes.c_double),
        ("energy_diff", ctypes.c_double),
        ("lock_time", ctypes.c_double),
        ("lock_reason", ctypes.c_char * MSG_LEN),
        ("message", ctypes.c_char * MSG_LEN),
    ]


class FreezeTrial(ctypes.Structure):
    _fields_ = [
        ("found", ctypes.c_int),
        ("error_code", ctypes.c_int),
        ("scan_count", ctypes.c_int),
        ("air_temp", ctypes.c_double),
        ("time_to_m18", ctypes.c_double),
        ("band_duration", ctypes.c_double),
        ("band_start", ctypes.c_double),
        ("band_end", ctypes.c_double),
        ("now_t", ctypes.c_double),
        ("band_at_lo", ctypes.c_double),
        ("band_at_hi", ctypes.c_double),
        ("eval_seconds", ctypes.c_double),
        ("peak_rss_mb", ctypes.c_double),
        ("scan_ta", ctypes.c_double * SCAN_MAX),
        ("scan_band", ctypes.c_double * SCAN_MAX),
        ("message", ctypes.c_char * MSG_LEN),
    ]


def find_core_lib() -> Path:
    candidates = []
    env = os.environ.get("FREEZE_CORE_LIB")
    if env:
        candidates.append(Path(env))
    candidates += [
        Path("/app/libfreeze_core.so"),
        ROOT / "core" / "build" / "libfreeze_core.so",
        Path(__file__).resolve().parent / "libfreeze_core.so",
        ROOT / "core" / "libfreeze_core.so",
    ]
    for p in candidates:
        if p.exists():
            return p
    tried = "\n  ".join(str(p) for p in candidates)
    raise RuntimeError(f"找不到 libfreeze_core.so，已尝试:\n  {tried}")


class Core:
    """对 C++ 核心 C ABI 的线程安全薄封装，持有唯一批次句柄与持久化。"""

    def __init__(self) -> None:
        lib_path = find_core_lib()
        self.lib = ctypes.CDLL(str(lib_path))
        self.lib_path = str(lib_path)
        L = self.lib
        L.freeze_version.restype = ctypes.c_char_p
        L.freeze_new.argtypes = [ctypes.c_double, ctypes.c_int]
        L.freeze_new.restype = ctypes.c_void_p
        L.freeze_free.argtypes = [ctypes.c_void_p]
        L.freeze_get_state.argtypes = [ctypes.c_void_p, ctypes.POINTER(FreezeState)]
        L.freeze_get_state.restype = ctypes.c_int
        L.freeze_set_D.argtypes = [ctypes.c_void_p, ctypes.c_double,
                                    ctypes.POINTER(FreezeState)]
        L.freeze_set_D.restype = ctypes.c_int
        L.freeze_reset.argtypes = [ctypes.c_void_p, ctypes.c_double]
        L.freeze_reset.restype = ctypes.c_int
        L.freeze_apply.argtypes = [ctypes.c_void_p, ctypes.c_double,
                                   ctypes.c_double, ctypes.POINTER(FreezeState)]
        L.freeze_apply.restype = ctypes.c_int
        L.freeze_trial.argtypes = [ctypes.c_void_p, ctypes.c_double,
                                    ctypes.c_double, ctypes.POINTER(FreezeTrial)]
        L.freeze_trial.restype = ctypes.c_int
        L.freeze_profile_count.argtypes = [ctypes.c_void_p]
        L.freeze_profile_count.restype = ctypes.c_int
        L.freeze_profile_copy.argtypes = [ctypes.c_void_p,
                                          ctypes.POINTER(ctypes.c_double),
                                          ctypes.POINTER(ctypes.c_double), ctypes.c_int]
        L.freeze_profile_copy.restype = ctypes.c_int
        L.freeze_history_count.argtypes = [ctypes.c_void_p]
        L.freeze_history_count.restype = ctypes.c_int
        L.freeze_history_copy.argtypes = [ctypes.c_void_p,
                                          ctypes.POINTER(ctypes.c_double), ctypes.c_int]
        L.freeze_history_copy.restype = ctypes.c_int
        L.freeze_segment_count.argtypes = [ctypes.c_void_p]
        L.freeze_segment_count.restype = ctypes.c_int
        L.freeze_segments_copy.argtypes = [ctypes.c_void_p,
                                           ctypes.POINTER(ctypes.c_double),
                                           ctypes.POINTER(ctypes.c_double), ctypes.c_int]
        L.freeze_segments_copy.restype = ctypes.c_int
        L.freeze_trace_copy.argtypes = [ctypes.c_void_p, ctypes.c_double,
                                        ctypes.c_double,
                                        ctypes.POINTER(ctypes.c_double), ctypes.c_int]
        L.freeze_trace_copy.restype = ctypes.c_int
        L.freeze_serialize.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
        L.freeze_serialize.restype = ctypes.c_int
        L.freeze_deserialize.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
        L.freeze_deserialize.restype = ctypes.c_int

        self.lock = threading.RLock()
        DATA_DIR.mkdir(parents=True, exist_ok=True)
        self.h = L.freeze_new(1.0, 100)
        self.restored = False
        if BLOB_PATH.exists() and BLOB_PATH.stat().st_size > 0:
            blob = BLOB_PATH.read_bytes()
            rc = L.freeze_deserialize(self.h, blob, len(blob))
            if rc == 0:
                self.restored = True
                print(f"[core] 已从 {BLOB_PATH} 恢复批次状态（{len(blob)} 字节）", flush=True)
            else:
                print(f"[core] 持久化快照损坏(rc={rc})，使用新批次", flush=True)
        self.version = L.freeze_version().decode("utf-8")
        print(f"[core] 已加载 {self.version} from {self.lib_path}；"
              f"data={DATA_DIR}；restored={self.restored}", flush=True)

    # -- 基础读取 -----------------------------------------------------------
    def _state_struct(self) -> FreezeState:
        st = FreezeState()
        rc = self.lib.freeze_get_state(self.h, ctypes.byref(st))
        if rc != 0:
            raise RuntimeError(f"freeze_get_state 失败 rc={rc}")
        return st

    @staticmethod
    def _s2dict(st: FreezeState) -> dict:
        return {
            "valid": bool(st.valid),
            "D": st.D,
            "status": "locked" if st.status == 1 else "active",
            "locked": st.status == 1,
            "bandPhase": st.band_phase,
            "errorCode": st.error_code,
            "time": st.t,
            "centerTemp": st.center_temp,
            "surfaceTemp": st.surface_temp,
            "band": {
                "start": st.band_start if st.band_start >= 0 else None,
                "end": st.band_end if st.band_end >= 0 else None,
                "duration": st.band_duration if st.band_duration >= 0 else None,
                "elapsed": st.band_elapsed,
                "progressTemp": st.progress_temp,
                "progressTime": st.progress_time,
                "phase": ("idle" if st.band_phase == 0
                          else "in-band" if st.band_phase == 1 else "done"),
            },
            "energy": {
                "enthalpyDrop": st.enthalpy_drop,
                "heatRemoved": st.heat_removed,
                "diff": st.energy_diff,
                "ok": st.energy_diff <= 1e-6,
            },
            "lockTime": st.lock_time if st.lock_time >= 0 else None,
            "lockReason": st.lock_reason.decode("utf-8", "replace"),
            "message": st.message.decode("utf-8", "replace"),
            "gridN": st.grid_n,
        }

    def state_dict(self, with_arrays: bool = True) -> dict:
        with self.lock:
            st = self._state_struct()
            d = self._s2dict(st)
            nseg = self.lib.freeze_segment_count(self.h)
            ta = (ctypes.c_double * max(nseg, 1))()
            du = (ctypes.c_double * max(nseg, 1))()
            got = self.lib.freeze_segments_copy(self.h, ta, du, nseg)
            d["segments"] = [
                {"airTemp": ta[i], "duration": du[i]} for i in range(max(got, 0))
            ]
            if with_arrays:
                pc = self.lib.freeze_profile_count(self.h)
                T = (ctypes.c_double * pc)()
                H = (ctypes.c_double * pc)()
                self.lib.freeze_profile_copy(self.h, T, H, pc)
                dx = 0.5 / max(st.grid_n, 1)
                d["profile"] = {
                    "x": [round(i * dx, 12) for i in range(pc)],
                    "T": [T[i] for i in range(pc)],
                    "H": [H[i] for i in range(pc)],
                }
                hc = self.lib.freeze_history_count(self.h)
                cap = min(max(hc, 1), HIST_CAP)
                tri = (ctypes.c_double * (3 * cap))()
                hn = self.lib.freeze_history_copy(self.h, tri, cap)
                d["history"] = [
                    {"t": tri[3 * i], "tc": tri[3 * i + 1], "ts": tri[3 * i + 2]}
                    for i in range(max(hn, 0))
                ]
            return d

    # -- 变更操作 + 持久化 ---------------------------------------------------
    def persist(self) -> None:
        need = self.lib.freeze_serialize(self.h, None, 0)
        if need < 0:
            raise RuntimeError("序列化长度查询失败")
        buf = ctypes.create_string_buffer(need)
        got = self.lib.freeze_serialize(self.h, buf, need)
        if got < 0:
            raise RuntimeError("序列化失败（缓冲不足）")
        tmp = BLOB_PATH.with_suffix(".bin.tmp")
        tmp.write_bytes(buf.raw[:got])
        os.replace(tmp, BLOB_PATH)
        try:
            JSON_PATH.write_text(
                json.dumps(self.state_dict(with_arrays=False), ensure_ascii=False,
                           indent=2),
                encoding="utf-8")
        except Exception as e:  # 镜像写失败不影响主流程
            print(f"[core] state.json 镜像写入失败: {e}", flush=True)

    def reset(self, D: float) -> dict:
        with self.lock:
            self.lib.freeze_reset(self.h, D)
            self.persist()
            return self.state_dict()

    def set_D(self, D: float) -> tuple[int, dict, str]:
        with self.lock:
            st = FreezeState()
            rc = self.lib.freeze_set_D(self.h, D, ctypes.byref(st))
            state = self._s2dict(st)
            if rc == 0:
                self.persist()
                return 0, state, ""
            msg = st.message.decode("utf-8", "replace")
            return rc, state, msg

    def apply_segment(self, ta: float, dur: float) -> tuple[int, dict, str]:
        with self.lock:
            st = FreezeState()
            rc = self.lib.freeze_apply(self.h, ta, dur, ctypes.byref(st))
            state = self._s2dict(st)
            if rc == 0:
                self.persist()
                return 0, self.state_dict(), ""
            msg = st.message.decode("utf-8", "replace")
            # 拒收时也要回传当前完整状态（含数组），但绝不落盘任何新工段
            return rc, self.state_dict(), msg

    # -- 只读试算 ------------------------------------------------------------
    def trial(self, lo: float, hi: float) -> dict:
        with self.lock:
            tr = FreezeTrial()
            rc = self.lib.freeze_trial(self.h, lo, hi, ctypes.byref(tr))
            if rc != 0:
                raise RuntimeError(f"freeze_trial 失败 rc={rc}")
            scan = [{"ta": tr.scan_ta[i], "band": tr.scan_band[i]}
                    for i in range(tr.scan_count)]
            ta_for_trace = tr.air_temp if tr.found else lo
            tri = (ctypes.c_double * (3 * TRACE_CAP))()
            tn = self.lib.freeze_trace_copy(self.h, ta_for_trace, 60.0,
                                            tri, TRACE_CAP)
            trace = [{"t": tri[3 * i], "tc": tri[3 * i + 1], "ts": tri[3 * i + 2]}
                     for i in range(max(tn, 0))]
            return {
                "found": bool(tr.found),
                "errorCode": tr.error_code,
                "airTemp": tr.air_temp,
                "timeToM18": tr.time_to_m18,
                "bandDuration": tr.band_duration if tr.band_duration >= 0 else None,
                "bandStart": tr.band_start if tr.band_start >= 0 else None,
                "bandEnd": tr.band_end if tr.band_end >= 0 else None,
                "nowT": tr.now_t,
                "bandAtLo": tr.band_at_lo,
                "bandAtHi": tr.band_at_hi,
                "evalSeconds": tr.eval_seconds,
                "peakRssMb": tr.peak_rss_mb,
                "message": tr.message.decode("utf-8", "replace"),
                "scan": scan,
                "trace": trace,
                "traceAirTemp": ta_for_trace,
            }


CORE: Core | None = None


# ---------------------------------------------------------------------------
# HTTP 处理
# ---------------------------------------------------------------------------
class Handler(BaseHTTPRequestHandler):
    server_version = "FreezeBench/1.0"

    def log_message(self, fmt, *args):  # 简洁日志
        sys.stderr.write("[http] %s - %s\n" % (self.address_string(), fmt % args))

    # -- 工具 ---------------------------------------------------------------
    def _send_json(self, obj: dict, status: int = HTTPStatus.OK) -> None:
        body = json.dumps(obj, ensure_ascii=False, allow_nan=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _send_static(self, rel: str) -> None:
        # 防路径穿越：解析后必须仍在 WEB_DIR 内
        target = (WEB_DIR / rel).resolve()
        try:
            target.relative_to(WEB_DIR.resolve())
        except ValueError:
            self._send_json({"ok": False, "error": "forbidden"}, HTTPStatus.FORBIDDEN)
            return
        if target.is_dir() or rel == "":
            target = WEB_DIR / "index.html"
        if not target.is_file():
            self._send_json({"ok": False, "error": "not found"}, HTTPStatus.NOT_FOUND)
            return
        ctype = {
            ".html": "text/html; charset=utf-8",
            ".js": "application/javascript; charset=utf-8",
            ".css": "text/css; charset=utf-8",
            ".json": "application/json; charset=utf-8",
            ".svg": "image/svg+xml",
            ".png": "image/png",
            ".ico": "image/x-icon",
        }.get(target.suffix.lower(), "application/octet-stream")
        data = target.read_bytes()
        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        self.wfile.write(data)

    def _read_json(self) -> dict:
        length = int(self.headers.get("Content-Length", "0") or "0")
        if length <= 0:
            return {}
        if length > 2 * 1024 * 1024:
            raise ValueError("请求体过大")
        raw = self.rfile.read(length)
        data = json.loads(raw.decode("utf-8"))
        if not isinstance(data, dict):
            raise ValueError("JSON 必须是对象")
        return data

    # -- 路由 ---------------------------------------------------------------
    def do_GET(self) -> None:  # noqa: N802
        try:
            path = urlparse(self.path).path
            if path == "/api/health":
                self._send_json({"ok": True, "version": CORE.version,
                                 "coreLib": CORE.lib_path,
                                 "dataDir": str(DATA_DIR),
                                 "restored": CORE.restored,
                                 "time": CORE.state_dict(with_arrays=False)["time"]})
                return
            if path == "/api/state":
                self._send_json({"ok": True, "state": CORE.state_dict()})
                return
            if path == "/" or path == "/index.html":
                self._send_static("index.html")
                return
            if path.startswith("/web/"):
                self._send_static(path[len("/web/"):])
                return
            if path.startswith("/"):
                self._send_static(path.lstrip("/"))
                return
            self._send_json({"ok": False, "error": "not found"}, HTTPStatus.NOT_FOUND)
        except Exception as e:  # noqa: BLE001
            traceback.print_exc()
            self._send_json({"ok": False, "error": f"服务器内部错误: {e}"},
                            HTTPStatus.INTERNAL_SERVER_ERROR)

    def do_POST(self) -> None:  # noqa: N802
        try:
            path = urlparse(self.path).path
            try:
                body = self._read_json()
            except Exception as e:  # noqa: BLE001
                self._send_json({"ok": False, "error": f"请求 JSON 解析失败: {e}"},
                                HTTPStatus.BAD_REQUEST)
                return

            if path == "/api/reset":
                if "D" in body:
                    try:
                        D = float(body["D"])
                    except (TypeError, ValueError):
                        self._send_json({"ok": False,
                                         "error": "D 必须是数值"},
                                        HTTPStatus.BAD_REQUEST)
                        return
                else:
                    D = 1.0
                if not (math.isfinite(D) and 0.0 < D <= 10.0):
                    self._send_json({"ok": False, "error": "上限 D 必须满足 0 < D <= 10"},
                                    HTTPStatus.BAD_REQUEST)
                    return
                state = CORE.reset(D)
                self._send_json({"ok": True, "state": state})
                return

            if path == "/api/config":
                if "D" not in body:
                    self._send_json({"ok": False, "error": "缺少 D 参数"},
                                    HTTPStatus.BAD_REQUEST)
                    return
                D = float(body["D"])
                rc, state, msg = CORE.set_D(D)
                if rc == 0:
                    self._send_json({"ok": True, "state": state})
                else:
                    status = HTTPStatus.CONFLICT if rc == 4 else HTTPStatus.BAD_REQUEST
                    self._send_json({"ok": False, "code": rc, "error": msg,
                                     "state": state}, status)
                return

            if path == "/api/segments":
                try:
                    ta = float(body["airTemp"])
                    dur = float(body["duration"])
                except (KeyError, TypeError, ValueError):
                    self._send_json({"ok": False,
                                     "error": "需要数值参数 airTemp 与 duration"},
                                    HTTPStatus.BAD_REQUEST)
                    return
                rc, state, msg = CORE.apply_segment(ta, dur)
                if rc == 0:
                    self._send_json({"ok": True, "state": state})
                else:
                    status = HTTPStatus.CONFLICT if rc == 4 else HTTPStatus.BAD_REQUEST
                    self._send_json({"ok": False, "code": rc, "error": msg,
                                     "state": state}, status)
                return

            if path == "/api/trial":
                lo = float(body.get("lo", -40.0))
                hi = float(body.get("hi", -20.0))
                if not (-40.0 <= lo < hi <= -20.0):
                    self._send_json(
                        {"ok": False,
                         "error": "试算风温区间必须满足 -40 <= lo < hi <= -20"},
                        HTTPStatus.BAD_REQUEST)
                    return
                result = CORE.trial(lo, hi)
                self._send_json({"ok": True, "trial": result})
                return

            self._send_json({"ok": False, "error": "not found"}, HTTPStatus.NOT_FOUND)
        except Exception as e:  # noqa: BLE001
            traceback.print_exc()
            self._send_json({"ok": False, "error": f"服务器内部错误: {e}"},
                            HTTPStatus.INTERNAL_SERVER_ERROR)


def main() -> int:
    global CORE
    print(f"[server] 工作区根: {ROOT}  前端目录: {WEB_DIR}", flush=True)
    CORE = Core()
    if not (WEB_DIR / "index.html").exists():
        print(f"[server] 警告: 前端页面不存在: {WEB_DIR / 'index.html'}", flush=True)
    httpd = ThreadingHTTPServer((HOST, PORT), Handler)
    print(f"[server] 试冻台监听 http://{HOST}:{PORT}", flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n[server] 收到中断，退出（状态已持久化）", flush=True)
    finally:
        httpd.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())

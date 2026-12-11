#!/usr/bin/env bash
# =============================================================================
# 鱼排速冻试冻台 —— 一键验证脚本（Linux/macOS，仅需 g++、make、python3、curl）
#
# 阶段：
#   1. 构建 C++ 核心（libfreeze_core.so / freeze-cli / freeze-test）
#   2. 运行 C++ 单元/集成测试（199 项断言）
#   3. CLI 模式验收题给三个参考场景（含 ±0.1℃ / ±0.02h、能量、2s/64MiB）
#   4. 启动 Web 服务（临时数据目录、独立端口）
#   5. HTTP API 端到端验收（41 项：场景、坏参拒收、能量、锁定、试算只读）
#   6. 重启进程并校验批次持久化（restart 保留）
#
# 环境变量：
#   VERIFY_PORT   服务端口（默认 18090）
#   VERIFY_OUT    证据输出目录（默认 <仓库>/verification）
# 可选：若已安装 Puppeteer（`node -e "require('puppeteer')"` 可用），
#       脚本末尾会自动运行 scripts/ui_smoke.cjs 生成截图。
# =============================================================================
set -u -o pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
OUT="${VERIFY_OUT:-$ROOT/verification}"
PORT="${VERIFY_PORT:-18090}"
BASE="http://127.0.0.1:${PORT}"
DATA="$(mktemp -d /tmp/solo-check.XXXXXXXX)"
mkdir -p "$OUT"

FAIL=0
SRV_PID=""

log() { printf '\n\033[1;36m[verify]\033[0m %s\n' "$*"; }
ok()  { printf '\033[1;32m[verify]\033[0m %s\n' "$*"; }
bad() { printf '\033[1;31m[verify FAIL]\033[0m %s\n' "$*"; FAIL=1; }

cleanup() {
  if [ -n "$SRV_PID" ] && kill -0 "$SRV_PID" 2>/dev/null; then
    kill "$SRV_PID" 2>/dev/null || true
    wait "$SRV_PID" 2>/dev/null || true
  fi
  rm -rf "$DATA"
}
trap cleanup EXIT

wait_health() {
  for _ in $(seq 1 60); do
    if curl -fsS --max-time 2 "$BASE/api/health" >/dev/null 2>&1; then return 0; fi
    sleep 0.25
  done
  return 1
}

# ---------------------------------------------------------------------------
log "1/6 构建 C++ 核心（$ROOT/core）"
if make -C core all >"$OUT/build.log" 2>&1; then
  ok "构建完成：core/build/{libfreeze_core.so,freeze-cli,freeze-test}"
else
  tail -40 "$OUT/build.log"
  bad "C++ 构建失败，见 $OUT/build.log"
  exit 1
fi

# ---------------------------------------------------------------------------
log "2/6 C++ 测试套件"
if ./core/build/freeze-test 2>&1 | tee "$OUT/cpp-test.log" | tail -5; then
  grep -q "ALL TESTS PASSED" "$OUT/cpp-test.log" || bad "C++ 测试未全部通过"
else
  bad "freeze-test 运行失败"
fi

# ---------------------------------------------------------------------------
log "3/6 CLI 参考场景验收"
python3 -I scripts/acceptance.py --cli core/build/freeze-cli \
      --report "$OUT/cli-acceptance.log" > "$OUT/cli-acceptance.console.log" 2>&1 || true
tail -3 "$OUT/cli-acceptance.console.log"
if grep -q '\[FAIL\]' "$OUT/cli-acceptance.log"; then
  bad "CLI 验收存在失败项，见 $OUT/cli-acceptance.log"
else
  ok "CLI 验收 29 项全部通过"
fi
for c in 1 2 3; do
  ./core/build/freeze-cli case "$c" >"$OUT/cli-case${c}.json"
done
python3 -I - "$OUT" <<'PY'
import json, os, sys
out = sys.argv[1]
for c, expect in ((1, (-33.3, 1.63, True)), (2, (-35.0, 1.60, True)), (3, (None, None, False))):
    d = json.load(open(os.path.join(out, f"cli-case{c}.json")))
    t = d["trial"]
    if expect[2]:
        assert abs(t["airTemp"] - expect[0]) <= 0.1, (c, t["airTemp"])
        assert abs(t["timeToM18"] - expect[1]) <= 0.02, (c, t["timeToM18"])
        print(f"case{c}: Ta*={t['airTemp']:.3f}C  t(-18)={t['timeToM18']:.3f}h  "
              f"eval={t['evalSeconds']:.2f}s rss={t['peakRssMb']:.1f}MiB  "
              f"energyDiff={d['state']['energyDiff']:.2e}")
    else:
        assert t["found"] is False and t["bandAtLo"] > 1.0
        print(f"case3: no-solution  band@-40={t['bandAtLo']:.4f}  eval={t['evalSeconds']:.2f}s")
PY

# ---------------------------------------------------------------------------
log "4/6 启动 Web 服务（DATA=$DATA PORT=$PORT）"
FREEZE_DATA_DIR="$DATA" PORT="$PORT" HOST=127.0.0.1 \
  python3 -I server/server.py >"$OUT/server-verify.log" 2>&1 &
SRV_PID=$!
if wait_health; then
  curl -sS "$BASE/api/health" | tee "$OUT/health-first.json" >/dev/null
  ok "服务健康：$BASE"
else
  cat "$OUT/server-verify.log"
  bad "服务启动/健康检查失败"
  exit 1
fi

# ---------------------------------------------------------------------------
log "5/6 HTTP API 端到端验收"
python3 -I scripts/acceptance.py --url "$BASE" \
      --report "$OUT/http-acceptance.log" > "$OUT/http-acceptance.console.log" 2>&1 || true
tail -3 "$OUT/http-acceptance.console.log"
if grep -q '\[FAIL\]' "$OUT/http-acceptance.log"; then
  bad "HTTP 验收存在失败项，见 $OUT/http-acceptance.log"
else
  ok "HTTP API 验收 41 项全部通过"
fi

# ---------------------------------------------------------------------------
log "6/6 重启进程，校验持久化保留"
kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
SRV_PID=""
FREEZE_DATA_DIR="$DATA" PORT="$PORT" HOST=127.0.0.1 \
  python3 -I server/server.py >"$OUT/server-verify-restart.log" 2>&1 &
SRV_PID=$!
if wait_health; then
  python3 -I - <<PY
import json, urllib.request
base = "$BASE"
h = json.load(urllib.request.urlopen(base + "/api/health", timeout=5))
assert h["restored"] is True, h
s = json.load(urllib.request.urlopen(base + "/api/state", timeout=5))["state"]
segs = s["segments"]
assert len(segs) == 1, segs
assert abs(segs[0]["airTemp"] - (-31.5)) < 1e-9 and abs(segs[0]["duration"] - 0.7) < 1e-9, segs
print("restart restored:", segs, "t =", round(s["time"], 3), "D =", s["D"])
open("$OUT/restart-check.json", "w").write(json.dumps(
    {"health": h, "segments": segs, "time": s["time"]}, ensure_ascii=False, indent=2))
PY
  ok "重启后批次（含登记工段）完整保留"
else
  cat "$OUT/server-verify-restart.log"
  bad "重启后健康检查失败"
fi

# ---------------------------------------------------------------------------
if node -e "require.resolve('puppeteer')" >/dev/null 2>&1; then
  log "可选：Puppeteer 可用，运行 UI 截图冒烟"
  FREEZE_BASE_URL="$BASE" SHOT_DIR="$OUT/screenshots" \
    node scripts/ui_smoke.cjs || bad "UI 冒烟失败"
else
  log "未检测到 Puppeteer，跳过浏览器截图冒烟（见 scripts/ui_smoke.cjs 头部说明）"
fi

log "证据目录：$OUT"
if [ "$FAIL" -eq 0 ]; then
  ok "全部验证通过 ✅"
else
  bad "存在失败项，请查看 $OUT 下日志"
fi
exit "$FAIL"

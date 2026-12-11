# 鱼排速冻试冻台（Freeze Bench）

鱼排（厚 1，初温 5 ℃，两面对流换热）速冻工艺的**网页试冻台**与 **C++ 求解核心**。
核心求解一维非稳态导热 + 分段体积焓相变，按“中心首次 ≤ −1 ℃ → 首次 ≤ −5 ℃”
计量**冰晶带时长 D_band**，支持已执行工段登记、批次持久化、能量守恒台账、
超限降级锁定，以及不改批次的只读试算：在恒定风温 ∈ [−40, −20] ℃ 中
求满足 `D_band ≤ D` 的**最高风温**与中心达 −18 ℃ 的时刻。

> 题给三个验收锚点（风温 ±0.1 ℃、时刻 ±0.02 h），本交付物默认分辨率下实测：

| 场景 | 登记工段 | 锚点 T风* / t(−18) | 实测 T风* | 实测 t(−18) | 结论 |
|---|---|---|---|---|---|
| D=1 新批 | 无 | −33.3 ℃ / 1.63 h | **−33.27 ℃** | **1.629 h** | 有解，带长 1.000 |
| 续批 | (−36, 0.5)、(−10, 0.1) | −35.0 ℃ / 1.60 h | **−34.99 ℃** | **1.601 h** | 有解，带长 1.000 |
| 续批 | (−35, 0.6)、(−5, 0.3) | 无解 | （−40 ℃ 带长 1.115 > 1） | — | **无解** |

核心试算实测耗时 ≤ 0.8 s（限 2 s），进程峰值 RSS ≤ ~22 MiB、
在 `RLIMIT_AS=64 MiB` 下仍可正常完成（限 64 MiB）；
累计焓降与散热量之差实测 ~1e-14（判据 ≤ 1e-6）。

---

## 1. 物理与数值模型

### 1.1 几何与边界（与参考数值标定一致）

“鱼排厚 1”按**整厚 1** 建模；两面工况对称，取半厚域 `x ∈ [0, L]`，`L = 0.5`：

- `x = 0`：中心对称面，`∂T/∂x = 0`；
- `x = L = 0.5`：表面，两面热流系数 `h = 2`，
  边界条件 `−k ∂T/∂x|_s = h (T_s − T_air)`，`k = 1`；
- 初始全场 `T = 5 ℃`。

> 该几何口径由题给锚点反演标定：取半厚 0.5、h=2 时，D=1 的临界风温恰为
> ≈ −33.3 ℃、中心 −18 ℃ 时刻 ≈ 1.63 h；若误取半厚 1 则结果完全偏离。

### 1.2 分段体积焓

体积焓 `H(T)`（斜率即体积热容）连续分段线性：

```
T ≥ −1            : H = 2·T
−5 ≤ T ≤ −1       : H = −2 + 27·(T + 1) = 27T + 25
T ≤ −5            : H = T − 105
```

反演 `T(H)` 同样分段。控制方程采用焓形式：

```
∂H/∂t = k · ∂²T/∂x²
```

### 1.3 离散与求解

- 节点中心型有限体积（节点 0=中心 … 节点 n=表面，n=100 默认，`dx=L/n`），
  中心/表面控制体为半宽、内部为全宽；离散算子与边界通量严格满足
  `Σ w_j G_j = −h(T_s−T_air)`，因此**焓降与边界散热在离散层面恒等**。
- 时间推进：焓形式**向后 Euler + Newton**（Jacobian 为三对角，Thomas 求解，
  半光滑分段热容取当前分支），默认步长 `dt = 0.004`；
  含中心阈值穿越的宏步自动回滚并用 8 子步细化，穿越时刻线性插值定位。
- 网格/步长收敛性：n∈{80,100,160}、dt∈{0.004,0.002} 下
  T风* 散布 < 0.005 ℃、t(−18) 散布 < 0.002 h（见 `verification/` 与
  `freeze-cli converge`）。

### 1.4 冰晶带与试算语义

- 批次时间轴是**全局绝对时间**：`t_m1` = 中心首次 ≤ −1 ℃，
  `t_m5` = 中心首次 ≤ −5 ℃，冰晶带时长 `D_band = t_m5 − t_m1`
  （跨“已登记工段 + 试算延续”，只记首次）。
- 登记工段按顺序从当前场状态恒定风温推进；工段是“已执行事实”，
  即使中途超限也完整推进到工段结束，随后批次置 **降级锁定**。
- 试算为**只读**：克隆当前批次（场、标记、台账、工段）后延续，
  不改写服务端批次；在 `[−40, −20]` 上：
  1. 17 点扫描 `D_band(Ta)` 供绘图与诊断；
  2. 若 `Ta=−20` 已满足 → 答案取区间最暖端 −20；
  3. 若 `Ta=−40` 仍不满足 → **无解**（返回最冷端带长）；
  4. 否则 28 次二分求 `D_band(Ta)=D` 的临界风温（可行性随降温单调），
     并在解处再跑一次完整延续，得到**批次绝对时刻** `t(中心≤−18)` 与轨迹。

---

## 2. 目录结构

```
/workspace
├── Dockerfile                # 多阶段镜像：gcc 构建+跑测试 → python:3.11-slim 运行
├── docker-compose.yml        # 一键启动（命名卷持久化 /data，端口 8080）
├── .dockerignore / .gitignore
├── core/                     # ★ 求解核心（C++17 库）
│   ├── freeze_core.h         #   C++ 类 freeze::Batch + extern "C" ABI（ctypes）
│   ├── freeze_core.cpp       #   有限体积/Newton/二分/序列化/ C ABI 实现
│   ├── json_min.hpp          #   CLI 用最小 JSON 解析/写出（零依赖）
│   ├── cli.cpp               #   freeze-cli：selftest / case 1|2|3 / trial(JSON) / converge
│   ├── test_core.cpp         #   199 项断言（参考场景/校验/锁定/持久化/只读/ABI/预算）
│   └── Makefile              #   make all / lib / cli / test / run-selftest
├── server/
│   └── server.py             # 零三方依赖 Web 后端（http.server + ctypes 加载 .so）
├── web/                      # 单页前端（原生 HTML/CSS/JS + Canvas，无构建、无 CDN）
│   ├── index.html  styles.css  app.js
├── scripts/
│   ├── acceptance.py         # 验收脚本：--cli 核心场景 / --url HTTP 全套（stdlib）
│   ├── verify.sh             # 一键验证：构建→测试→CLI→服务→HTTP→重启持久化
│   └── ui_smoke.cjs          # 可选 Puppeteer 截图冒烟（需自行安装 puppeteer）
└── verification/              # 验证证据（日志、参考 JSON、浏览器截图、汇总）
```

---

## 3. 快速开始

### 3.1 Docker Compose（推荐，题目指定方式）

```bash
cd /workspace
docker compose up --build        # 前台启动；或：docker compose up --build -d
# 浏览器打开 http://localhost:8080
```

- 服务监听容器内 `8080`，宿主默认映射 `8080`；端口冲突时：
  `FREEZE_PORT=18080 docker compose up --build`。
- 批次快照保存在命名卷 `freeze-fish-data:/data`（`batch.bin` 为 C++ 二进制快照，
  `state.json` 为可读镜像）；**容器重启/重建后自动恢复**已登记工段与批次状态。
- 镜像构建期会编译并运行 `freeze-test`（199 项断言），测试失败则构建失败。
- 停止：`docker compose down`（保留数据卷）；彻底清空：`docker compose down -v`。

> 镜像运行阶段仅需 glibc（核心 `.so` 已静态链接 libstdc++/libgcc），
> 运行时只依赖 `python:3.11-slim` 自带的 Python 标准库。

### 3.2 本地直接运行（无需 Docker）

依赖：`g++`（C++17）、`make`、`python3`（≥3.10，仅标准库）、`curl`。

```bash
cd /workspace/core && make all          # 产出 build/libfreeze_core.so、freeze-cli、freeze-test
./build/freeze-test                     # 199 项断言
./build/freeze-cli selftest              # 题给三场景 + 2s/64MiB/能量自检

cd /workspace
FREEZE_DATA_DIR=/tmp/freeze-data PORT=8080 python3 -I server/server.py
# 打开 http://localhost:8080
```

未设置 `FREEZE_CORE_LIB` 时，后端按
`$FREEZE_CORE_LIB` → `/app/libfreeze_core.so` → `core/build/libfreeze_core.so`
顺序查找；数据目录默认 `$FREEZE_DATA_DIR` → `/data`（存在时）→ `workspace/data`。

### 3.3 仅使用 C++ 核心 CLI

```bash
core/build/freeze-cli case 1            # 题给场景 1，输出完整 JSON（试算+轨迹+状态）
core/build/freeze-cli case 2
core/build/freeze-cli case 3
echo '{"D":1,"segments":[[-36,0.5],[-10,0.1]],"lo":-40,"hi":-20}' \
  | core/build/freeze-cli trial
core/build/freeze-cli converge          # 网格/步长收敛表
```

---

## 4. HTTP API

所有请求/响应均为 JSON；错误响应形如
`{"ok":false,"code":<码>,"error":"中文原因","state":{...当前完整状态...}}`，
**坏参拒收时 `state` 为未改变的批次**。

| 方法与路径 | 说明 |
|---|---|
| `GET /api/health` | 核心版本、库路径、数据目录、是否从快照恢复 |
| `GET /api/state` | 完整批次：D、状态/锁定原因、时刻、中心/表面温度、冰晶带、能量台账、工段、全场剖面、历史轨迹 |
| `POST /api/reset` | 新建批次，body `{"D":1.0}`（D 可省略，默认 1；`0<D≤10`） |
| `POST /api/config` | 设置 D，body `{"D":1.5}`；锁定批次返回 409/code=4 |
| `POST /api/segments` | 登记并推进工段，body `{"airTemp":-36,"duration":0.5}`；风温 `[-40,0]`、时长 `(0,10]` |
| `POST /api/trial` | 只读试算，body 可选 `{"lo":-40,"hi":-20}`（须 `-40≤lo<hi≤-20`） |

错误码：`1` D 非法；`2` 风温非法；`3` 时长非法；`4` 批次已锁定；`5` 试算区间非法。
HTTP 状态：参数错误 400，锁定冲突 409。

示例（复现题给场景 2）：

```bash
curl -s -X POST localhost:8080/api/reset   -d '{"D":1}'
curl -s -X POST localhost:8080/api/segments -d '{"airTemp":-36,"duration":0.5}'
curl -s -X POST localhost:8080/api/segments -d '{"airTemp":-10,"duration":0.1}'
curl -s -X POST localhost:8080/api/trial -d '{}' | python3 -m json.tool
# trial.trial.found=true  airTemp≈-34.99  timeToM18≈1.601  bandDuration≈1.0
# trial.trial.scan[] 为 17 点扫描；trial.trace[] 为解处延续轨迹 [[t,Tc,Ts],...]
```

`/api/state` 中关键字段：

```json
{
  "D": 1.0, "status": "active", "locked": false,
  "time": 0.6, "centerTemp": -1.057, "surfaceTemp": -5.588,
  "band": {"start": 0.442, "end": null, "duration": null,
           "elapsed": 0.158, "progressTemp": 0.014, "progressTime": 0.158,
           "phase": "in-band"},
  "energy": {"enthalpyDrop": 29.6924, "heatRemoved": 29.6924,
             "diff": 1.78e-14, "ok": true},
  "segments": [{"airTemp": -36.0, "duration": 0.5}, ...],
  "profile": {"x": [...101...], "T": [...], "H": [...]},
  "history": [{"t":0,"tc":5,"ts":5}, ...]
}
```

前端页面提供：批次/D 设置与新建、工段登记表、中心/表面/时刻仪表、
冰晶带进度条与时间预算、能量台账、风温—带长扫描图（含 D 线与最优/无解标记）、
含工段色带与 −1/−5/−18 阈值的温度历程图、试算结论卡与中文错误提示。
页面打开后会自动执行一次只读试算。

---

## 5. C++ 库集成

`core/freeze_core.h` 同时给出：

- **C++ API**：`freeze::Batch(D, gridN, dt)`、`setD`、`reset`、
  `applySegment(ta,dur,&err)`、`trial(lo,hi,bisections)`（const，只读）、
  `trace(ta)`、`state()`、`serialize()/loadBlob()` 等；
- **C ABI**（`extern "C"`，供 ctypes / 其它语言）：
  `freeze_new / freeze_free / freeze_get_state / freeze_set_D / freeze_reset /
  freeze_apply / freeze_trial / freeze_profile_copy / freeze_history_copy /
  freeze_segments_copy / freeze_trace_copy / freeze_serialize /
  freeze_deserialize / freeze_version`，
  结构体 `FreezeState`、`FreezeTrial` 布局见头文件（Python 侧镜像见
  `server/server.py`）。

Python ctypes 调用示例（服务端即此方式）：

```python
import ctypes
lib = ctypes.CDLL("core/build/libfreeze_core.so")
h = lib.freeze_new(1.0, 100)          # D=1, 100 个网格区间
st = FreezeState()
lib.freeze_apply(h, -36.0, 0.5, ctypes.byref(st))
lib.freeze_apply(h, -10.0, 0.1, ctypes.byref(st))
tr = FreezeTrial()
lib.freeze_trial(h, -40.0, -20.0, ctypes.byref(tr))
print(tr.found, tr.air_temp, tr.time_to_m18)
```

持久化：`freeze_serialize` 产出带魔数/版本的二进制快照（含全场 H、标记、
台账、工段、采样历史），服务端每次变更后原子写入 `batch.bin`；
启动时 `freeze_deserialize` 恢复。

---

## 6. 验收与证据

```bash
bash scripts/verify.sh                 # 全流程（默认端口 18090，证据写入 verification/）
python3 -I scripts/acceptance.py --cli core/build/freeze-cli
python3 -I scripts/acceptance.py --url http://127.0.0.1:8080
```

`verification/` 内已有本轮实测证据：

- `cpp-test.log`：**199 checks, 0 failures**；
- `cli-acceptance.log` / `cli-case{1,2,3}.json`：CLI 29 项检查与完整场景 JSON；
- `http-acceptance.log`：HTTP 41 项检查（含坏参 400/code、锁定 409/code、
  试算前后状态逐字段一致、重启标记工段恢复）；
- `restart-check.json`、`server-verify*.log`：重启持久化证据；
- `screenshots/01..06-*.png` 与 `ui-smoke-summary.json`：
  真实 Chromium（Puppeteer，含中文字体）下的新批/场景2/坏参/无解/锁定界面截图，
  控制台 0 错误、0 页面异常；
- `verify.log`：一键验证总日志。

可选浏览器截图：在装有 Puppeteer 的环境执行
`FREEZE_BASE_URL=http://127.0.0.1:8080 node scripts/ui_smoke.cjs`
（脚本头部有依赖说明）。

---

## 7. 行为约定与边界

- **参数域**：D ∈ (0, 10]；登记风温 ∈ [−40, 0]（闭）；登记时长 ∈ (0, 10]（左开右闭）；
  试算风温 ∈ [−40, −20]。任何非法参数在 C++ 与服务端双层拒绝，
  不触碰场、标记、台账、工段列表与持久化文件。
- **锁定**：登记推进后，若冰晶带已完成且 `D_band > D`，或带内经过时间已超过 D
  仍未到 −5 ℃，批次立即 `status=locked` 并记录中文原因与超限时刻；
  锁定后登记工段/修改 D 返回 409，仅可“新建批次”。锁定批次仍可执行只读试算。
- **试算不改批次**：`trial()` 为 const 且内部值克隆；测试用序列化字节比对与
  API 前后状态比对双重保证。
- **时间单位**：与题给工段时长/答案一致，数值时间单位即“小时”，
  系数 k=1、h=2、焓斜率均按题面数值直接使用，无需额外单位换算。
- 前端为纯静态资源，无外部 CDN/网络依赖，离线可用。

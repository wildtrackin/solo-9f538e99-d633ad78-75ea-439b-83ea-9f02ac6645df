/* 鱼排速冻试冻台前端（原生 JS，无构建、无外部依赖） */
'use strict';

const $ = (id) => document.getElementById(id);

const els = {
  coreVersion: $('coreVersion'),
  batchBadge: $('batchBadge'),
  refreshBtn: $('refreshBtn'),
  dInput: $('dInput'),
  setDBtn: $('setDBtn'),
  resetBtn: $('resetBtn'),
  lockBanner: $('lockBanner'),
  lockReason: $('lockReason'),
  msgLine: $('msgLine'),
  segForm: $('segForm'),
  taInput: $('taInput'),
  durInput: $('durInput'),
  segTbody: $('segTbody'),
  eDrop: $('eDrop'), eHeat: $('eHeat'), eDiff: $('eDiff'),
  centerTemp: $('centerTemp'), surfaceTemp: $('surfaceTemp'), batchTime: $('batchTime'),
  bandPhase: $('bandPhase'), bandFill: $('bandFill'),
  tM1: $('tM1'), tM5: $('tM5'), bandDur: $('bandDur'), dVal: $('dVal'),
  timeRatioText: $('timeRatioText'), timeRatioFill: $('timeRatioFill'),
  trialBtn: $('trialBtn'), trialMeta: $('trialMeta'), trialResult: $('trialResult'),
  scanChart: $('scanChart'), trajChart: $('trajChart'),
  toast: $('toast'),
};

let S = null;          // 最新 /api/state
let lastTrial = null; // 最近一次试算结果（不影响批次）
let toastTimer = null;

/* ---------------- 工具 ---------------- */
function fmt(x, digits = 2) {
  if (x === null || x === undefined || typeof x !== 'number' || !isFinite(x)) return '–';
  return x.toFixed(digits);
}
function fmtSci(x) {
  if (x === null || x === undefined || !isFinite(x)) return '–';
  if (x === 0) return '0';
  if (Math.abs(x) < 1e-3 || Math.abs(x) >= 1e5) return x.toExponential(2);
  return Number(x).toPrecision(4);
}
function toast(msg, kind = '') {
  els.toast.textContent = msg;
  els.toast.className = 'toast ' + kind;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => els.toast.classList.add('hidden'), 3600);
}
function setMsg(text, kind = '') {
  els.msgLine.textContent = text || '';
  els.msgLine.className = 'msg-line ' + kind;
}
async function api(path, opts = {}) {
  const ctrl = new AbortController();
  const timer = setTimeout(() => ctrl.abort(), 30000);
  try {
    const resp = await fetch(path, {
      headers: { 'Content-Type': 'application/json' },
      signal: ctrl.signal,
      ...opts,
    });
    const data = await resp.json().catch(() => ({}));
    return { status: resp.status, ok: resp.ok, data };
  } finally {
    clearTimeout(timer);
  }
}

/* ---------------- 渲染：顶部 / 批次 ---------------- */
function renderHeader() {
  if (!S) return;
  if (S.locked) {
    els.batchBadge.textContent = '降级锁定';
    els.batchBadge.className = 'badge badge-locked';
    els.lockBanner.classList.remove('hidden');
    els.lockReason.textContent = S.lockReason || '冰晶带超限，批次已锁定。';
  } else {
    els.batchBadge.textContent = '批次正常';
    els.batchBadge.className = 'badge badge-active';
    els.lockBanner.classList.add('hidden');
  }
  if (document.activeElement !== els.dInput) els.dInput.value = S.D;
  els.dVal.textContent = fmt(S.D, 2) + ' h';
}

function renderGauges() {
  if (!S) return;
  const tc = S.centerTemp, ts = S.surfaceTemp;
  els.centerTemp.innerHTML = fmt(tc, 2) + '<span>℃</span>';
  els.surfaceTemp.innerHTML = fmt(ts, 2) + '<span>℃</span>';
  els.batchTime.innerHTML = fmt(S.time, 3) + '<span>h</span>';
  els.centerTemp.className = 'gauge-value ' +
    (tc <= -18 ? 't-cold' : tc <= -1 ? 't-band' : 't-warm');
  els.surfaceTemp.className = 'gauge-value ' +
    (ts <= -18 ? 't-cold' : ts <= -1 ? 't-band' : 't-warm');

  const b = S.band;
  const phaseText = { idle: '未进入', 'in-band': '冰晶带穿越中', done: '冰晶带已完成' }[b.phase] || '–';
  els.bandPhase.textContent = phaseText;
  els.bandPhase.className = 'chip ' + (b.phase === 'done' ? 'chip' : b.phase === 'in-band' ? 'chip-muted' : 'chip-muted');
  els.bandFill.style.width = Math.round(b.progressTemp * 100) + '%';
  els.tM1.textContent = b.start === null ? '–' : fmt(b.start, 3) + ' h';
  els.tM5.textContent = b.end === null ? '–' : fmt(b.end, 3) + ' h';
  els.bandDur.textContent = b.duration === null ? '未完成' : fmt(b.duration, 3) + ' h';

  const used = b.duration !== null ? b.duration : b.elapsed;
  const ratio = S.D > 0 ? used / S.D : 0;
  els.timeRatioFill.style.width = Math.min(ratio, 1) * 100 + '%';
  els.timeRatioFill.classList.toggle('over', ratio > 1 + 1e-9);
  els.timeRatioText.textContent = (ratio * 100).toFixed(1) + '%' + (ratio > 1 ? '（已超限）' : '');

  const e = S.energy;
  els.eDrop.textContent = fmt(e.enthalpyDrop, 4);
  els.eHeat.textContent = fmt(e.heatRemoved, 4);
  els.eDiff.textContent = fmtSci(e.diff);
  els.eDiff.className = 'v ' + (e.ok ? 'v-ok' : 'v-bad');
}

function segEndTemps(segIndex, cumEnd) {
  if (!S.history || !S.history.length) return [null, null];
  let best = null, bd = Infinity;
  for (const p of S.history) {
    const d = Math.abs(p.t - cumEnd);
    if (d < bd) { bd = d; best = p; }
  }
  if (best && bd <= 0.05) return [best.tc, best.ts];
  return [null, null];
}

function renderSegments() {
  const segs = S.segments || [];
  if (!segs.length) {
    els.segTbody.innerHTML = '<tr><td colspan="6" class="empty">尚无已登记工段（新批初温 5℃）</td></tr>';
    return;
  }
  let cum = 0;
  els.segTbody.innerHTML = segs.map((g, i) => {
    const start = cum; cum += g.duration;
    const [tc, ts] = segEndTemps(i, cum);
    const cls = g.airTemp <= -30 ? 'ta-cold' : g.airTemp <= -10 ? 'ta-mid' : 'ta-warm';
    return `<tr>
      <td>${i + 1}</td>
      <td class="ta-cell ${cls}">${fmt(g.airTemp, 1)}</td>
      <td>${fmt(g.duration, 2)}</td>
      <td>${fmt(cum, 3)}</td>
      <td>${tc === null ? '–' : fmt(tc, 2)}</td>
      <td>${ts === null ? '–' : fmt(ts, 2)}</td>
    </tr>`;
  }).join('');
}

function renderAll() {
  if (!S) return;
  renderHeader();
  renderGauges();
  renderSegments();
  drawTrajectory();
  drawScan();
}

/* ---------------- 试算结果面板 ---------------- */
function renderTrial() {
  const T = lastTrial;
  if (!T) {
    els.trialResult.innerHTML =
      '<div class="trial-placeholder">尚未试算。试算将从当前批次状态出发，在 −40～−20℃ 中二分搜索满足冰晶带 D 约束的最高恒定风温，并给出中心达 −18℃ 的时刻。</div>';
    els.trialMeta.textContent = '';
    return;
  }
  els.trialMeta.textContent = `核心求解 ${fmt(T.evalSeconds, 3)} s · 峰值 RSS ${fmt(T.peakRssMb, 1)} MiB（限 2 s / 64 MiB）`;
  if (T.found) {
    els.trialResult.innerHTML = `
      <div class="trial-grid">
        <div class="trial-cell solution">
          <div class="k">最高可行恒定风温 T风*</div>
          <div class="v">${fmt(T.airTemp, 2)}<small> ℃</small></div>
        </div>
        <div class="trial-cell">
          <div class="k">中心首次达 −18℃ 时刻（批次绝对时刻）</div>
          <div class="v">${fmt(T.timeToM18, 3)}<small> h</small></div>
        </div>
        <div class="trial-cell">
          <div class="k">该风温下冰晶带时长 / D=${fmt(S.D, 1)}</div>
          <div class="v" style="color:${T.bandDuration !== null && T.bandDuration <= S.D + 1e-6 ? '#0a7a6b' : '#c0392b'}">${fmt(T.bandDuration, 3)}<small> h</small></div>
        </div>
      </div>
      <div class="trial-message">${escapeHtml(T.message || '')}</div>`;
  } else {
    els.trialResult.innerHTML = `
      <div class="trial-nosolution">
        <b>无解：[−40, −20]℃ 内不存在满足 D=${fmt(S.D, 1)} 的恒定风温</b><br/>
        即使采用区间最冷风温 −40℃，全程冰晶带时长仍为 <b>${fmt(T.bandAtLo, 3)} h</b>（&gt; D）；
        −20℃ 时为 ${fmt(T.bandAtHi, 3)} h。请调整已登记工段或放宽 D 后重新试算。
        <div class="trial-message">${escapeHtml(T.message || '')}</div>
      </div>`;
  }
}

function escapeHtml(s) {
  return String(s).replace(/[&<>"']/g, (c) =>
    ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
}

/* ---------------- Canvas 通用折线图 ---------------- */
function setupCanvas(canvas) {
  const dpr = window.devicePixelRatio || 1;
  const cssW = Math.max(canvas.clientWidth, 280);
  const cssH = canvas.clientHeight || 240;
  if (canvas.width !== Math.round(cssW * dpr) || canvas.height !== Math.round(cssH * dpr)) {
    canvas.width = Math.round(cssW * dpr);
    canvas.height = Math.round(cssH * dpr);
  }
  const ctx = canvas.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, cssW, cssH);
  return { ctx, w: cssW, h: cssH };
}

function niceTicks(min, max, target = 5) {
  const span = max - min || 1;
  const raw = span / target;
  const mag = Math.pow(10, Math.floor(Math.log10(raw)));
  const norm = raw / mag;
  const step = (norm < 1.5 ? 1 : norm < 3 ? 2 : norm < 7 ? 5 : 10) * mag;
  const lo = Math.floor(min / step) * step;
  const hi = Math.ceil(max / step) * step;
  const ticks = [];
  for (let v = lo; v <= hi + step * 0.5; v += step) ticks.push(Number(v.toFixed(10)));
  return { ticks, step };
}

function drawAxes(ctx, W, H, M, xr, yr, xFmt, yFmt) {
  const X = (x) => M.l + ((x - xr[0]) / (xr[1] - xr[0])) * W;
  const Y = (y) => M.t + H - ((y - yr[0]) / (yr[1] - yr[0])) * H;
  ctx.font = '11px system-ui, sans-serif';
  ctx.lineWidth = 1;
  // 网格 + y 刻度
  const yt = niceTicks(yr[0], yr[1], 5);
  ctx.textAlign = 'right'; ctx.textBaseline = 'middle';
  for (const v of yt.ticks) {
    const y = Y(v);
    ctx.strokeStyle = '#e8eef6';
    ctx.beginPath(); ctx.moveTo(M.l, y); ctx.lineTo(M.l + W, y); ctx.stroke();
    ctx.fillStyle = '#7c8da3';
    ctx.fillText(yFmt(v), M.l - 7, y);
  }
  const xt = niceTicks(xr[0], xr[1], 7);
  ctx.textAlign = 'center'; ctx.textBaseline = 'top';
  for (const v of xt.ticks) {
    const x = X(v);
    ctx.strokeStyle = '#eef3f9';
    ctx.beginPath(); ctx.moveTo(x, M.t); ctx.lineTo(x, M.t + H); ctx.stroke();
    ctx.fillStyle = '#7c8da3';
    ctx.fillText(xFmt(v), x, M.t + H + 7);
  }
  // 边框
  ctx.strokeStyle = '#cdd9e8';
  ctx.strokeRect(M.l, M.t, W, H);
  return { X, Y };
}

/* ---------------- 温度历程图 ---------------- */
function drawTrajectory() {
  const canvas = els.trajChart;
  if (!S) return;
  const { ctx, w, h } = setupCanvas(canvas);
  const M = { l: 46, r: 58, t: 14, b: 34 };
  const W = w - M.l - M.r, H = h - M.t - M.b;

  const hist = S.history || [];
  const tr = lastTrial && lastTrial.trace ? lastTrial.trace : [];
  let tMax = S.time || 0;
  let yMin = -20, yMax = 6;
  const consider = (p) => {
    if (p && isFinite(p.t)) tMax = Math.max(tMax, p.t);
    if (p && isFinite(p.tc)) { yMin = Math.min(yMin, p.tc - 2); yMax = Math.max(yMax, p.tc + 1); }
    if (p && isFinite(p.ts)) { yMin = Math.min(yMin, p.ts - 2); yMax = Math.max(yMax, p.ts + 1); }
  };
  hist.forEach(consider); tr.forEach(consider);
  yMin = Math.min(yMin, -20);
  tMax = Math.max(tMax, 0.5);

  const xr = [0, tMax * 1.02], yr = [Math.floor(yMin / 5) * 5, Math.ceil(yMax / 5) * 5];
  const map = drawAxes(ctx, W, H, M, xr, yr, (v) => v.toFixed(1), (v) => v.toFixed(0));
  const { X, Y } = map;

  // 工段背景色带（按累计时长）
  let acc = 0;
  (S.segments || []).forEach((g) => {
    const x0 = X(acc), x1 = X(acc + g.duration);
    acc += g.duration;
    const cold = g.airTemp <= -20;
    ctx.fillStyle = cold ? 'rgba(29,111,184,0.07)' : 'rgba(217,119,6,0.08)';
    ctx.fillRect(x0, M.t, Math.max(x1 - x0, 1), H);
    if (x1 - x0 > 46) {
      ctx.save();
      ctx.fillStyle = cold ? '#5b8bb8' : '#c08a3e';
      ctx.font = '10px system-ui'; ctx.textAlign = 'left'; ctx.textBaseline = 'top';
      ctx.fillText((g.airTemp > 0 ? '+' : '') + g.airTemp + '℃', x0 + 3, M.t + 3);
      ctx.restore();
    }
  });

  // 冰晶带阴影（优先试算给出的全程区间）
  let bs = S.band.start, be = S.band.end;
  if (lastTrial && lastTrial.found && lastTrial.bandStart !== null) {
    bs = lastTrial.bandStart; be = lastTrial.bandEnd;
  }
  if (bs !== null && bs !== undefined && be !== null && be !== undefined && be > bs) {
    ctx.fillStyle = 'rgba(217,119,6,0.13)';
    ctx.fillRect(X(bs), M.t, Math.max(X(be) - X(bs), 1), H);
    ctx.fillStyle = '#b45309'; ctx.font = '11px system-ui'; ctx.textAlign = 'center';
    ctx.fillText('冰晶带', (X(bs) + X(be)) / 2, M.t + 15);
  }

  // 阈值线
  const thresholds = [
    { y: -1, c: '#d97706', d: [6, 4], label: '−1℃' },
    { y: -5, c: '#c0392b', d: [6, 4], label: '−5℃' },
    { y: -18, c: '#2b4acb', d: [2, 3], label: '−18℃' },
  ];
  ctx.font = '10.5px system-ui';
  thresholds.forEach((t) => {
    const y = Y(t.y);
    ctx.save(); ctx.strokeStyle = t.c; ctx.lineWidth = 1.3; ctx.setLineDash(t.d);
    ctx.beginPath(); ctx.moveTo(M.l, y); ctx.lineTo(M.l + W, y); ctx.stroke(); ctx.restore();
    ctx.fillStyle = t.c; ctx.textAlign = 'left'; ctx.textBaseline = 'bottom';
    ctx.fillText(t.label, M.l + W + 3, y - 1);
  });

  // 折线
  const line = (pts, key, color, width, dash) => {
    if (!pts || pts.length < 2) return;
    ctx.save(); ctx.strokeStyle = color; ctx.lineWidth = width;
    ctx.lineJoin = 'round'; ctx.lineCap = 'round'; ctx.setLineDash(dash || []);
    ctx.beginPath();
    pts.forEach((p, i) => { const x = X(p.t), y = Y(p[key]); i ? ctx.lineTo(x, y) : ctx.moveTo(x, y); });
    ctx.stroke(); ctx.restore();
  };
  line(hist, 'tc', '#d97706', 2.2, []);
  line(hist, 'ts', '#1d6fb8', 2.2, []);
  line(tr, 'tc', '#0e9f8a', 2, [7, 4]);
  line(tr, 'ts', '#57b7a8', 1.6, [3, 3]);

  // −18 时刻标记
  if (lastTrial && lastTrial.timeToM18 !== null && isFinite(lastTrial.timeToM18)) {
    const x = X(lastTrial.timeToM18), y = Y(-18);
    ctx.save();
    ctx.fillStyle = '#2b4acb'; ctx.beginPath(); ctx.arc(x, y, 4.5, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = '#2b4acb'; ctx.font = '11px system-ui'; ctx.textAlign = 'center'; ctx.textBaseline = 'bottom';
    ctx.fillText('t(−18)=' + fmt(lastTrial.timeToM18, 2), x, y - 8);
    ctx.restore();
  }
  // 轴标题
  ctx.fillStyle = '#7c8da3'; ctx.font = '11px system-ui';
  ctx.textAlign = 'center'; ctx.fillText('时间 h（批次绝对时刻）', M.l + W / 2, h - 6);
  ctx.save(); ctx.translate(13, M.t + H / 2); ctx.rotate(-Math.PI / 2);
  ctx.textAlign = 'center'; ctx.fillText('温度 ℃', 0, 0); ctx.restore();
}

/* ---------------- 扫描曲线图 ---------------- */
function drawScan() {
  const canvas = els.scanChart;
  const { ctx, w, h } = setupCanvas(canvas);
  const M = { l: 46, r: 16, t: 14, b: 34 };
  const W = w - M.l - M.r, H = h - M.t - M.b;

  const scan = lastTrial && lastTrial.scan ? lastTrial.scan.slice().sort((a, b) => a.ta - b.ta) : [];
  const D = S ? S.D : 1;
  let yMax = Math.max(D * 1.25, 1.2);
  scan.forEach((p) => { if (isFinite(p.band) && p.band < 1e8) yMax = Math.max(yMax, p.band * 1.08); });
  const xr = [-40, -20], yr = [0, Math.ceil(yMax * 10) / 10];
  const map = drawAxes(ctx, W, H, M, xr, yr, (v) => v.toFixed(0), (v) => v.toFixed(1));
  const { X, Y } = map;

  // D 水平线
  ctx.save(); ctx.strokeStyle = '#c0392b'; ctx.lineWidth = 1.6; ctx.setLineDash([7, 4]);
  ctx.beginPath(); ctx.moveTo(M.l, Y(D)); ctx.lineTo(M.l + W, Y(D)); ctx.stroke(); ctx.restore();
  ctx.fillStyle = '#c0392b'; ctx.font = '11px system-ui'; ctx.textAlign = 'right'; ctx.textBaseline = 'bottom';
  ctx.fillText('D = ' + fmt(D, 1), M.l + W - 4, Y(D) - 3);

  if (!scan.length) {
    ctx.fillStyle = '#9aa9bc'; ctx.font = '13px system-ui'; ctx.textAlign = 'center'; ctx.textBaseline = 'middle';
    ctx.fillText('执行试算后显示风温—冰晶带时长扫描曲线', M.l + W / 2, M.t + H / 2);
    return;
  }
  ctx.save(); ctx.strokeStyle = '#0b6fb3'; ctx.lineWidth = 2.2; ctx.lineJoin = 'round';
  ctx.beginPath();
  scan.forEach((p, i) => {
    const yv = Math.min(p.band, yr[1]);
    const x = X(p.ta), y = Y(yv);
    i ? ctx.lineTo(x, y) : ctx.moveTo(x, y);
  });
  ctx.stroke(); ctx.restore();
  scan.forEach((p) => {
    ctx.fillStyle = '#0b6fb3';
    ctx.beginPath(); ctx.arc(X(p.ta), Y(Math.min(p.band, yr[1])), 2.6, 0, Math.PI * 2); ctx.fill();
  });

  if (lastTrial.found) {
    const x = X(lastTrial.airTemp), y = Y(Math.min(lastTrial.bandDuration, yr[1]));
    ctx.fillStyle = '#0e9f8a'; ctx.strokeStyle = '#fff'; ctx.lineWidth = 2;
    ctx.beginPath(); ctx.arc(x, y, 6, 0, Math.PI * 2); ctx.fill(); ctx.stroke();
    ctx.fillStyle = '#0a7a6b'; ctx.font = 'bold 12px system-ui'; ctx.textAlign = 'center'; ctx.textBaseline = 'bottom';
    ctx.fillText('T风*=' + fmt(lastTrial.airTemp, 1), x, y - 9);
  } else {
    const x = X(-40), y = Y(Math.min(lastTrial.bandAtLo, yr[1]));
    ctx.fillStyle = '#c0392b'; ctx.strokeStyle = '#fff'; ctx.lineWidth = 2;
    ctx.beginPath(); ctx.arc(x, y, 6, 0, Math.PI * 2); ctx.fill(); ctx.stroke();
    ctx.fillStyle = '#c0392b'; ctx.font = 'bold 12px system-ui'; ctx.textAlign = 'left'; ctx.textBaseline = 'bottom';
    ctx.fillText('−40℃ 仍超限 → 无解', x + 8, y - 6);
  }
  ctx.fillStyle = '#7c8da3'; ctx.font = '11px system-ui';
  ctx.textAlign = 'center'; ctx.fillText('恒定风温 ℃', M.l + W / 2, h - 6);
  ctx.save(); ctx.translate(13, M.t + H / 2); ctx.rotate(-Math.PI / 2);
  ctx.textAlign = 'center'; ctx.fillText('冰晶带时长 h', 0, 0); ctx.restore();
}

/* ---------------- 动作 ---------------- */
async function refreshState(silent = false) {
  const r = await api('/api/state');
  if (r.ok && r.data.ok) {
    S = r.data.state;
    renderAll();
  } else if (!silent) {
    toast('状态获取失败', 'err');
  }
}

async function runTrial() {
  els.trialBtn.disabled = true;
  const old = els.trialBtn.textContent;
  els.trialBtn.textContent = '试算中（核心计算 ≤ 2 s）…';
  try {
    const t0 = performance.now();
    const r = await api('/api/trial', { method: 'POST', body: JSON.stringify({}) });
    if (r.ok && r.data.ok) {
      lastTrial = r.data.trial;
      renderTrial();
      drawScan(); drawTrajectory();
      const T = lastTrial;
      toast(T.found
        ? `试算完成：最高风温 ${fmt(T.airTemp, 1)}℃，中心 −18℃ 时刻 ${fmt(T.timeToM18, 2)} h（${((performance.now() - t0) / 1000).toFixed(2)}s 含网络）`
        : '试算完成：给定区间内无解', T.found ? 'ok' : 'err');
    } else {
      toast('试算失败：' + (r.data.error || r.status), 'err');
    }
  } catch (e) {
    toast('试算请求异常：' + e.message, 'err');
  } finally {
    els.trialBtn.disabled = false;
    els.trialBtn.textContent = old;
  }
}

function clientValidateSegment() {
  const ta = parseFloat(els.taInput.value);
  const dur = parseFloat(els.durInput.value);
  let bad = false;
  els.taInput.classList.toggle('invalid', !isFinite(ta) || ta < -40 || ta > 0);
  els.durInput.classList.toggle('invalid', !isFinite(dur) || dur <= 0 || dur > 10);
  if (!isFinite(ta) || ta < -40 || ta > 0) { setMsg('风温必须在 [−40, 0] ℃ 范围内。', 'err'); bad = true; }
  if (!isFinite(dur) || dur <= 0 || dur > 10) { setMsg('时长必须满足 0 < 时长 ≤ 10。', 'err'); bad = true; }
  return { ta, dur, bad };
}

els.segForm.addEventListener('submit', async (ev) => {
  ev.preventDefault();
  const { ta, dur, bad } = clientValidateSegment();
  if (bad) { toast('参数不合法，批次未改变', 'err'); return; }
  const btn = els.segForm.querySelector('button');
  btn.disabled = true; btn.textContent = '推进中…';
  try {
    const r = await api('/api/segments', { method: 'POST', body: JSON.stringify({ airTemp: ta, duration: dur }) });
    if (r.data && r.data.state) { S = r.data.state; renderAll(); }
    if (r.ok && r.data.ok) {
      lastTrial = null; renderTrial(); drawScan();
      setMsg(r.data.state.message || '工段已登记并推进。', 'ok');
      toast(`工段 (${fmt(ta, 1)}℃, ${fmt(dur, 2)}h) 已推进`, 'ok');
      els.taInput.value = ''; els.durInput.value = '';
      els.taInput.classList.remove('invalid'); els.durInput.classList.remove('invalid');
    } else {
      setMsg(r.data?.error || '登记被拒收', 'err');
      toast(r.data?.error || '登记被拒收，原状保留', 'err');
    }
  } catch (e) {
    toast('请求异常：' + e.message, 'err');
  } finally {
    btn.disabled = false; btn.textContent = '登记并推进批次';
  }
});

els.setDBtn.addEventListener('click', async () => {
  const D = parseFloat(els.dInput.value);
  if (!isFinite(D) || D <= 0 || D > 10) {
    els.dInput.classList.add('invalid');
    setMsg('D 必须满足 0 < D ≤ 10。', 'err');
    toast('D 取值非法，未修改', 'err');
    return;
  }
  els.dInput.classList.remove('invalid');
  els.setDBtn.disabled = true;
  try {
    const r = await api('/api/config', { method: 'POST', body: JSON.stringify({ D }) });
    if (r.data && r.data.state) { S = r.data.state; renderAll(); }
    if (r.ok && r.data.ok) {
      setMsg('D 已设置为 ' + fmt(D, 2) + '。', 'ok');
      toast('D 已更新', 'ok');
      lastTrial = null; renderTrial(); drawScan();
    } else {
      setMsg(r.data?.error || '设置被拒收', 'err');
      toast(r.data?.error || '设置被拒收', 'err');
    }
  } catch (e) { toast('请求异常：' + e.message, 'err'); }
  finally { els.setDBtn.disabled = false; }
});

els.resetBtn.addEventListener('click', async () => {
  const D = parseFloat(els.dInput.value);
  const dOk = isFinite(D) && D > 0 && D <= 10;
  const msg = '新建批次将清空当前批次的全部工段与锁定状态（持久化数据也会被覆盖），确定继续？';
  if (!window.confirm(msg)) return;
  const r = await api('/api/reset', { method: 'POST', body: JSON.stringify({ D: dOk ? D : 1 }) });
  if (r.ok && r.data.ok) {
    S = r.data.state; lastTrial = null;
    renderAll(); renderTrial();
    setMsg('已新建批次（初温 5℃）。', 'ok');
    toast('已新建批次', 'ok');
  } else {
    toast('新建批次失败：' + (r.data.error || r.status), 'err');
  }
});

els.trialBtn.addEventListener('click', runTrial);
els.refreshBtn.addEventListener('click', () => refreshState());
window.addEventListener('resize', () => { drawTrajectory(); drawScan(); });

/* ---------------- 启动 ---------------- */
(async function init() {
  try {
    const h = await api('/api/health');
    if (h.ok && h.data.ok) els.coreVersion.textContent = h.data.version + (h.data.restored ? ' · 已恢复' : ' · 新批');
  } catch (_) { els.coreVersion.textContent = '核心未连接'; }
  await refreshState(true);
  renderTrial();
  // 打开页面后自动试算一次，直接给出当前批次的参考结论（只读）
  runTrial();
})();

/*
 * UI 冒烟 + 截图取证（可选，需要 Puppeteer）。
 * 用法示例：
 *   npm install puppeteer   # 或在任意工具目录安装并用 NODE_PATH 指向其 node_modules
 *   FREEZE_BASE_URL=http://127.0.0.1:8080 \
 *   NODE_PATH=/path/to/node_modules PUPPETEER_CACHE_DIR=/path/to/puppeteer-cache \
 *   node scripts/ui_smoke.cjs
 * 产物：verification/screenshots/*.png 与 verification/ui-smoke-summary.json
 * 无浏览器环境时不影响核心/API 验收（scripts/verify.sh 不依赖本脚本）。
 */
const path = require('path');
const fs = require('fs');
const puppeteer = require('puppeteer');

const ROOT = path.resolve(__dirname, '..');
const BASE = process.env.FREEZE_BASE_URL || 'http://127.0.0.1:8080';
const OUT = process.env.SHOT_DIR || path.join(ROOT, 'verification', 'screenshots');
const SUMMARY = process.env.UI_SUMMARY || path.join(ROOT, 'verification', 'ui-smoke-summary.json');
fs.mkdirSync(OUT, { recursive: true });

const sleep = (ms) => new Promise(r => setTimeout(r, ms));

(async () => {
  const browser = await puppeteer.launch({
    headless: 'new',
    args: ['--no-sandbox', '--disable-setuid-sandbox', '--disable-dev-shm-usage',
           '--disable-gpu', '--window-size=1440,1100'],
  });
  const page = await browser.newPage();
  await page.setViewport({ width: 1440, height: 1100, deviceScaleFactor: 1 });
  const consoleErrors = [];
  const pageErrors = [];
  page.on('console', m => { if (m.type() === 'error') consoleErrors.push(m.text()); });
  page.on('pageerror', e => pageErrors.push(String(e)));
  page.on('dialog', d => d.accept().catch(() => {}));

  const summary = { base: BASE, steps: [], consoleErrors, pageErrors };
  const shot = async (name) => {
    await sleep(450); // 等 canvas 重绘
    const p = path.join(OUT, name);
    await page.screenshot({ path: p, fullPage: true });
    console.log('shot', p);
  };
  const trialText = async () => page.$eval('#trialResult', el => el.innerText.replace(/\s+/g, ' ').trim());
  const segCount = async () => page.$$eval('#segTbody tr', trs =>
    trs.some(t => t.querySelector('td.empty')) ? 0 : trs.length);
  const waitTrial = async (kind) => {
    if (kind === 'found') await page.waitForSelector('#trialResult .trial-cell.solution', { timeout: 20000 });
    else await page.waitForSelector('#trialResult .trial-nosolution', { timeout: 20000 });
    await sleep(300);
  };
  const submitSeg = async (ta, dur, expectResponse = true) => {
    await page.$eval('#taInput', el => { el.value = ''; });
    await page.$eval('#durInput', el => { el.value = ''; });
    await page.type('#taInput', String(ta));
    await page.type('#durInput', String(dur));
    if (expectResponse) {
      await Promise.all([
        page.waitForResponse(r => r.url().includes('/api/segments') && r.request().method() === 'POST', { timeout: 12000 }),
        page.click('#segForm button[type=submit]'),
      ]).catch(e => console.log('wait response:', e.message));
    } else {
      await page.click('#segForm button[type=submit]');
    }
    await sleep(500);
  };
  const clickTrial = async () => {
    await Promise.all([
      page.waitForResponse(r => r.url().includes('/api/trial'), { timeout: 20000 }),
      page.click('#trialBtn'),
    ]);
  };
  const resetBatch = async (D = 1) => {
    await page.$eval('#dInput', (el, d) => { el.value = String(d); }, D);
    await page.click('#resetBtn');
    await sleep(700);
  };

  // 0) 打开页面（服务端当前是验收脚本留下的标记批次），等待自动试算
  await page.goto(BASE + '/', { waitUntil: 'networkidle2', timeout: 30000 });
  await page.waitForFunction(() => {
    const r = document.querySelector('#trialResult');
    return r && (r.querySelector('.trial-cell') || r.querySelector('.trial-nosolution'));
  }, { timeout: 25000 });
  await sleep(800);
  summary.steps.push({ step: 'initial-auto-trial', text: await trialText() });
  await shot('01-initial.png');

  // 1) 场景1：新批 D=1
  await resetBatch(1);
  await clickTrial();
  await waitTrial('found');
  summary.steps.push({ step: 'case1', text: await trialText() });
  await shot('02-case1-new-batch.png');

  // 2) 场景2：登记两段
  await submitSeg(-36, 0.5);
  const n1 = await segCount();
  await submitSeg(-10, 0.1);
  const n2 = await segCount();
  await clickTrial();
  await waitTrial('found');
  summary.steps.push({ step: 'case2', segRowsAfterFirst: n1, segRowsAfterSecond: n2, text: await trialText() });
  await shot('03-case2-registered.png');

  // 3) 坏参 UI 反馈（novalidate + 前端校验拦截，不发请求、不改变两段）
  await submitSeg(5, 0.5, false);
  await sleep(300);
  const badToast = await page.$eval('#toast', el => el.textContent.trim()).catch(() => '');
  const badMsg = await page.$eval('#msgLine', el => el.textContent.trim()).catch(() => '');
  const taInvalid = await page.$eval('#taInput', el => el.classList.contains('invalid'));
  const nBad = await segCount();
  summary.steps.push({ step: 'bad-param', toast: badToast, msg: badMsg, taInvalid, segRows: nBad });
  await shot('04-bad-param-rejected.png');

  // 4) 场景3：重置后登记无解组合
  await resetBatch(1);
  await submitSeg(-35, 0.6);
  await submitSeg(-5, 0.3);
  await clickTrial();
  await waitTrial('nosolution');
  summary.steps.push({ step: 'case3-nosolution', text: await trialText() });
  await shot('05-case3-no-solution.png');

  // 5) 锁定界面
  await resetBatch(0.2);
  await submitSeg(-30, 2.0);
  await sleep(500);
  const locked = await page.$eval('#batchBadge', el => el.textContent.trim());
  const lockShown = await page.$eval('#lockBanner', el => !el.classList.contains('hidden'));
  summary.steps.push({ step: 'lock', badge: locked, bannerShown: lockShown });
  await shot('06-locked.png');

  fs.writeFileSync(SUMMARY, JSON.stringify(summary, null, 2), 'utf-8');
  console.log('SUMMARY', JSON.stringify(summary, null, 2));
  await browser.close();

  const hardErrors = pageErrors.concat(consoleErrors.filter(e => !/favicon|Failed to load resource/i.test(e)));
  if (hardErrors.length) { console.error('UI ERRORS:', hardErrors); process.exit(2); }
  console.log('UI SMOKE OK');
})().catch(e => { console.error(e); process.exit(1); });

// agent.js — the cloud AI assistant's settings window (the LCD 1.85B, agentcloud.h): the provider dropdown (OpenAI,
// Groq, OpenRouter, custom OpenAI-compatible), price list under it, API key, base URL, model dropdowns (each option
// with its price; picking one updates the prices box at once), voice and response format. Kept on this computer in
// studio/secrets/agent.json (never in the project, never in git) and sent to the board over USB with the `agent`
// commands. The key is never sent back to the page — only whether one is saved and its last 4 letters.
import { T, RU } from './i18n.js';

const $ = (id) => document.getElementById(id);
const X = '<svg viewBox="0 0 14 14" aria-hidden="true"><path d="M3 3l8 8M11 3l-8 8"/></svg>';
const EYE = '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M1.6 8s2.4-4 6.4-4 6.4 4 6.4 4-2.4 4-6.4 4S1.6 8 1.6 8z"/><circle cx="8" cy="8" r="1.9"/></svg>';
const EYE_OFF = '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M2 2l12 12M6.4 6.5A2 2 0 0 0 9.5 9.6M4.2 4.5C2.6 5.8 1.6 8 1.6 8s2.4 4 6.4 4c1.3 0 2.5-.4 3.4-.9M7 4.1c.3 0 .7-.1 1-.1 4 0 6.4 4 6.4 4s-.5 1-1.5 2"/></svg>';
const el = (tag, cls, text) => Object.assign(document.createElement(tag), { className: cls, ...(text !== undefined && { textContent: text }) });
const P_HINT = {
  openai: "OpenAI: take a key at platform.openai.com — the models below work out of the box.",
  groq: "Groq: free tier — take a key at console.groq.com; check models and voice in Groq's docs.",
  openrouter: "OpenRouter: one key for many models at openrouter.ai/keys — the models and voice below can be changed.",
  custom: "Custom: any OpenAI-compatible API with /audio/transcriptions, /chat/completions and /audio/speech.",
};
const ROLES = ['stt', 'llm', 'tts'];
let open = null;

export function initAgent() {
  for (const id of ['agent-btn', 'start-agent']) {
    const b = $(id);
    if (b) b.addEventListener('click', (e) => { e.stopPropagation(); openAgent(); });
  }
}

export function openAgent(initialTab = 'settings') {
  if (open) { if (open.setTab) open.setTab(initialTab); return open; }
  const ov = el('div', 'agent-ov');
  ov.innerHTML = `<section class="agent-win" role="dialog" aria-label="AI assistant" tabindex="-1">
      <button class="upd-x agent-x" aria-label="Close">${X}</button>
      <div class="agent-head"><b>AI assistant</b><span></span></div>
      <div class="seg agent-tabs" role="tablist">
        <button type="button" data-tab="settings" class="on" role="tab">Settings</button>
        <button type="button" data-tab="sessions" role="tab">Sessions</button>
        <button type="button" data-tab="memory" role="tab">Memory</button>
      </div>
      <div class="agent-pane" data-pane="settings">
        <label class="agent-row agent-provrow"><span>Provider</span><select class="select agent-provider"></select></label>
        <div class="agent-hint"></div>
        <div class="agent-prices" hidden>
          <div class="agent-prices-h"></div>
          <ul class="agent-prices-list"></ul>
          <div class="agent-prices-note"></div>
        </div>
        <div class="agent-form">
          <label class="agent-row"><span>API key</span>
            <div class="agent-field"><input class="agent-key" type="password" autocomplete="new-password" spellcheck="false"><button type="button" class="icon-btn agent-eye" aria-label="Show"></button></div>
          </label>
          <div class="agent-keyline"><span class="agent-kstatus"></span><button type="button" class="ghost agent-clear" hidden></button></div>
          <label class="agent-row"><span>Base URL</span>
            <div class="agent-field"><input class="agent-url" type="text" spellcheck="false" autocomplete="off"></div>
          </label>
          <div class="agent-grid2">
            <label class="agent-row"><span>STT model</span>
              <select class="select agent-model-sel" data-role="stt"></select>
              <div class="agent-field agent-model-in" data-role="stt" hidden><input type="text" spellcheck="false" autocomplete="off"></div>
            </label>
            <label class="agent-row"><span>LLM model</span>
              <select class="select agent-model-sel" data-role="llm"></select>
              <div class="agent-field agent-model-in" data-role="llm" hidden><input type="text" spellcheck="false" autocomplete="off"></div>
            </label>
            <label class="agent-row"><span>TTS model</span>
              <select class="select agent-model-sel" data-role="tts"></select>
              <div class="agent-field agent-model-in" data-role="tts" hidden><input type="text" spellcheck="false" autocomplete="off"></div>
            </label>
            <label class="agent-row"><span>Voice</span><div class="agent-field"><input class="agent-voice" type="text" spellcheck="false" autocomplete="off"></div></label>
          </div>
          <label class="agent-row"><span>Response format</span>
            <select class="select agent-fmt"><option value="pcm">pcm — raw 24 kHz</option><option value="wav">wav</option></select>
          </label>
          <div class="agent-keynote"></div>
        </div>
        <div class="agent-res" hidden></div>
        <div class="agent-foot"><span class="agent-note"></span><button class="ghost agent-cancel">Cancel</button><button class="ghost agent-test">Test on board</button><button class="primary agent-save">Save</button></div>
      </div>
      <div class="agent-pane" data-pane="sessions" hidden>
        <div class="agent-sess-head">
          <button type="button" class="primary agent-sess-new">New session</button>
          <button type="button" class="ghost agent-sess-refresh">Refresh</button>
          <span class="agent-sess-note"></span>
        </div>
        <div class="agent-sess-wrap">
          <ul class="agent-sess-list"></ul>
          <div class="agent-sess-detail"></div>
        </div>
        <div class="agent-res agent-sres" hidden></div>
      </div>
      <div class="agent-pane" data-pane="memory" hidden>
        <div class="agent-mem-head"><span>Long-term memory</span><span class="agent-mem-count" translate="no">0 / 1200</span></div>
        <textarea class="agent-mem-text" rows="8" maxlength="1200" spellcheck="false"></textarea>
        <div class="agent-hint">What the assistant remembers about you permanently. It is sent with every question. You can also say "remember ..." / "запомни ..." on the watch.</div>
        <div class="agent-res agent-mres" hidden></div>
        <div class="agent-foot"><span class="agent-note">Saved on the board's flash, survives reboots and Load.</span><button type="button" class="ghost agent-mem-reload">Reload</button><button type="button" class="primary agent-mem-save">Save memory</button></div>
      </div>
    </section>`;
  document.body.append(ov);
  requestAnimationFrame(() => ov.classList.add('on'));

  const q = (s) => ov.querySelector(s);
  const inputs = { url: q('.agent-url'), voice: q('.agent-voice') };
  const keyIn = q('.agent-key'), fmtSel = q('.agent-fmt'), provSel = q('.agent-provider');
  const modelSel = { stt: q('.agent-model-sel[data-role="stt"]'), llm: q('.agent-model-sel[data-role="llm"]'), tts: q('.agent-model-sel[data-role="tts"]') };
  const modelIn = { stt: q('.agent-model-in[data-role="stt"] input'), llm: q('.agent-model-in[data-role="llm"] input'), tts: q('.agent-model-in[data-role="tts"] input') };
  const st = { provider: 'openai', presets: [], key: '', clear: false, keySet: false, keyTail: '', fmt: 'pcm', busy: false,
    catalogs: { stt: [], llm: [], tts: [] }, catalogNote: '', catalogProv: '', catalogSeq: 0 };
  const presetOf = (id) => st.presets.find((p) => p.id === id);
  const setT = (sel, key, ...args) => { const e = q(sel); if (e) e.textContent = T(key, ...args); };

  // Static words (the page's language)
  setT('.agent-head b', 'AI assistant');
  setT('.agent-head span', 'Cloud voice assistant on the board over Wi-Fi. Settings are kept on this computer and sent to the board over USB.');
  const labels = ov.querySelectorAll('.agent-row > span');
  const labelKeys = ['Provider', 'API key', 'Base URL', 'STT model', 'LLM model', 'TTS model', 'Voice', 'Response format'];
  labels.forEach((sp, k) => { if (labelKeys[k]) sp.textContent = T(labelKeys[k]); });
  keyIn.placeholder = T('sk-…');
  q('.agent-eye').innerHTML = EYE;
  q('.agent-eye').title = T('Show');
  q('.agent-eye').setAttribute('aria-label', T('Show'));
  q('.agent-cancel').textContent = T('Cancel');
  q('.agent-test').textContent = T('Test on board');
  q('.agent-save').textContent = T('Save');
  q('.agent-keynote').textContent = T('The key is kept in secrets/agent.json on this computer and in the board\'s flash. It never goes into the project or git.');
  q('.agent-x').setAttribute('aria-label', T('Close'));
  provSel.setAttribute('aria-label', T('Provider'));
  setT('.agent-note', 'Save also sends the settings to the board over USB.');
  ov.querySelectorAll('.agent-tabs button').forEach((b) => { b.textContent = T(b.dataset.tab === 'settings' ? 'Settings' : b.dataset.tab === 'sessions' ? 'Sessions' : 'Memory'); });
  q('.agent-sess-new').textContent = T('New session');
  q('.agent-sess-refresh').textContent = T('Refresh');
  q('.agent-mem-head > span').textContent = T('Long-term memory');
  q('.agent-mem-text').placeholder = T('No memory yet — add facts you want the assistant to keep in mind');
  q('.agent-mem-reload').textContent = T('Reload');
  q('.agent-mem-save').textContent = T('Save memory');
  const memIntro = q('.agent-pane[data-pane="memory"] .agent-hint');
  memIntro.textContent = T('What the assistant remembers about you permanently. It is sent with every question. You can also say "remember ..." / "запомни ..." on the watch.');
  const memNote = q('.agent-pane[data-pane="memory"] .agent-foot .agent-note');
  memNote.textContent = T("Saved on the board's flash, survives reboots and Load.");

  const close = () => {
    document.removeEventListener('keydown', keys, true);
    ov.classList.remove('on');
    setTimeout(() => ov.remove(), 200);
    open = null;
  };
  const keys = (e) => {
    if (e.key === 'Escape') e.stopPropagation(), e.preventDefault(), close();
    if (ov.contains(e.target)) e.stopPropagation();  // (the editor's own keys wait)
  };
  document.addEventListener('keydown', keys, true);
  ov.addEventListener('pointerdown', (e) => { if (e.target === ov) close(); });
  q('.agent-x').onclick = q('.agent-cancel').onclick = close;

  const showRes = (kind, text) => {
    const r = q('.agent-res');
    r.hidden = !text;
    r.className = 'agent-res' + (kind ? ' ' + kind : '');
    r.textContent = text || '';
  };
  const setOptions = () => {
    provSel.replaceChildren(...st.presets.map((p) => {
      const o = el('option', '', T(p.name));
      o.value = p.id;
      return o;
    }));
    provSel.value = st.provider;
  };
  const updateHint = () => { q('.agent-hint').textContent = T(P_HINT[st.provider] || P_HINT.custom); };
  const renderPrices = (items, note) => {
    const box = q('.agent-prices'), list = q('.agent-prices-list'), noteEl = q('.agent-prices-note');
    box.hidden = false;
    q('.agent-prices-h').textContent = T('Prices');
    list.hidden = !items.length;
    list.replaceChildren(...items.map((it) => {
      const li = el('li', '');
      li.append(el('span', 'pr-role', T(String(it.role || '').toUpperCase())),
        el('span', 'pr-model', it.model || ''), el('span', 'pr-price', it.price || ''));
      return li;
    }));
    noteEl.textContent = note || '';
  };
  const catalogItem = (role) => (st.catalogs[role] || []).find((x) => x.id === (st[role] || '').trim()) || null;
  const showCatalogPrices = () => {
    if (st.provider === 'custom') {
      renderPrices([], T('Prices depend on your API provider'));
      return true;
    }
    const items = [];
    for (const r of ROLES) {
      const it = catalogItem(r);
      if (!it) return false;
      items.push({ role: r, model: it.id, price: it.price });
    }
    renderPrices(items, st.catalogNote || '');
    return true;
  };
  let priceTimer = 0, priceSeq = 0;
  const renderLoadingPrices = () => {
    const box = q('.agent-prices');
    box.hidden = false;
    q('.agent-prices-h').textContent = T('Prices');
    q('.agent-prices-note').textContent = '';
    q('.agent-prices-list').hidden = false;
    q('.agent-prices-list').replaceChildren(el('li', 'pr-loading', T('Loading…')));
  };
  const loadPrices = (delay = 0) => {  // server fallback when a model is not in the catalog (a custom typed id)
    clearTimeout(priceTimer);
    priceTimer = setTimeout(async () => {
      if (showCatalogPrices()) return;
      const seq = ++priceSeq;
      renderLoadingPrices();
      const qs = new URLSearchParams({ provider: st.provider, stt: st.stt || '', llm: st.llm || '', tts: st.tts || '',
        lang: RU ? 'ru' : 'en' });
      try {
        const r = await fetch('/api/agent/prices?' + qs);
        const j = await r.json();
        if (seq === priceSeq) renderPrices(j.items || [], j.note || '');
      } catch (e) {
        if (seq === priceSeq) renderPrices([], T('Prices unavailable'));
      }
    }, delay);
  };
  const syncInputs = () => {
    for (const k of Object.keys(inputs)) inputs[k].value = st[k] || '';
    fmtSel.value = st.fmt === 'wav' ? 'wav' : 'pcm';
  };
  const fillModelOptions = () => {
    for (const role of ROLES) {
      const sel = modelSel[role], wrap = q(`.agent-model-in[data-role="${role}"]`), inp = modelIn[role];
      const items = st.catalogs[role] || [];
      sel.disabled = false;
      if (!items.length) {
        sel.hidden = true;
        wrap.hidden = false;
        inp.value = st[role] || '';
        continue;
      }
      const cur = (st[role] || '').trim();
      const found = items.some((x) => x.id === cur);
      const opts = items.map((x) => {
        const o = el('option', '', x.id + ' — ' + (x.short || x.price || ''));
        o.value = x.id;
        return o;
      });
      const cu = el('option', '', T('Custom model…'));
      cu.value = '__custom__';
      opts.push(cu);
      sel.replaceChildren(...opts);
      sel.hidden = false;
      if (found) {
        sel.value = cur;
        wrap.hidden = true;
      } else {
        sel.value = '__custom__';
        wrap.hidden = false;
        inp.value = cur;
      }
    }
  };
  const renderKey = () => {
    keyIn.type = eyeShown ? 'text' : 'password';
    const has = st.keySet && !st.clear;
    keyIn.placeholder = st.clear ? T('No key') : has ? T('Saved: ••••{0} — leave empty to keep', st.keyTail) : T('sk-…');
    q('.agent-kstatus').textContent = st.key.trim() ? T('New key will be saved') : st.clear ? T('The key will be cleared') : has ? T('Key saved: ••••{0}', st.keyTail) : T('No key yet');
    const c = q('.agent-clear');
    c.hidden = !st.keySet;
    c.textContent = st.clear ? T('Keep saved key') : T('Clear key');
  };
  let eyeShown = false;
  const renderAll = () => { setOptions(); updateHint(); renderKey(); };

  const loadCatalog = async () => {
    const prov = st.provider;
    const seq = ++st.catalogSeq;
    if (prov === 'custom') {
      st.catalogs = { stt: [], llm: [], tts: [] };
      st.catalogNote = '';
      st.catalogProv = 'custom';
      fillModelOptions();
      showCatalogPrices();
      return;
    }
    if (st.catalogProv === prov && ROLES.some((r) => (st.catalogs[r] || []).length)) {
      fillModelOptions();
      showCatalogPrices();
      return;
    }
    renderLoadingPrices();
    for (const r of ROLES) {
      modelSel[r].disabled = true;
      q(`.agent-model-in[data-role="${r}"]`).hidden = true;
      modelSel[r].hidden = false;
      modelSel[r].replaceChildren(el('option', '', T('Loading…')));
    }
    try {
      const r = await fetch('/api/agent/catalog?' + new URLSearchParams({ provider: prov, lang: RU ? 'ru' : 'en' }));
      const j = await r.json();
      if (seq !== st.catalogSeq) return;
      st.catalogs = j.roles || { stt: [], llm: [], tts: [] };
      st.catalogNote = j.note || '';
      st.catalogProv = prov;
      fillModelOptions();
      if (!showCatalogPrices()) loadPrices();
    } catch (e) {
      if (seq !== st.catalogSeq) return;
      st.catalogs = { stt: [], llm: [], tts: [] };
      st.catalogNote = '';
      st.catalogProv = prov;
      fillModelOptions();
      loadPrices();
    }
  };

  provSel.onchange = () => {
    st.provider = provSel.value;
    const pre = presetOf(st.provider);
    if (pre && st.provider !== 'custom') {
      for (const k of ['url', 'stt', 'llm', 'tts', 'voice', 'fmt']) if (pre[k] !== undefined) st[k] = pre[k];
      syncInputs();
    }
    updateHint();
    loadCatalog();
  };
  for (const role of ROLES) {
    modelSel[role].onchange = () => {
      const v = modelSel[role].value;
      const wrap = q(`.agent-model-in[data-role="${role}"]`);
      if (v === '__custom__') {
        wrap.hidden = false;
        modelIn[role].value = st[role] || '';
        modelIn[role].focus();
        loadPrices(250);
      } else {
        st[role] = v;
        wrap.hidden = true;
        if (!showCatalogPrices()) loadPrices();
      }
    };
    modelIn[role].oninput = () => {
      st[role] = modelIn[role].value;
      loadPrices(300);
    };
  }
  for (const [k, inp] of Object.entries(inputs)) {
    inp.oninput = () => {
      st[k] = inp.value;
      const pre = presetOf(st.provider);
      if (k === 'url' && pre && st.provider !== 'custom' && (st.url || '').trim().replace(/\/+$/, '') !== pre.url) {
        st.provider = 'custom';
        provSel.value = 'custom';
        updateHint();
        loadCatalog();
      }
    };
  }
  fmtSel.onchange = () => { st.fmt = fmtSel.value; };
  keyIn.oninput = () => {
    st.key = keyIn.value;
    if (st.clear && st.key.trim()) st.clear = false;
    renderKey();
  };
  q('.agent-eye').onclick = () => {
    eyeShown = !eyeShown;
    keyIn.type = eyeShown ? 'text' : 'password';
    q('.agent-eye').innerHTML = eyeShown ? EYE_OFF : EYE;
    q('.agent-eye').title = T(eyeShown ? 'Hide' : 'Show');
  };
  q('.agent-clear').onclick = () => {
    st.clear = !st.clear;
    if (st.clear) st.key = '', keyIn.value = '';
    renderKey();
  };

  const applyConfig = (cfg) => {
    for (const k of ['url', 'stt', 'llm', 'tts', 'voice', 'fmt']) if (typeof cfg[k] === 'string') st[k] = cfg[k];
    st.provider = st.presets.some((p) => p.id === cfg.provider) ? cfg.provider : 'custom';
    st.keySet = !!cfg.key_set;
    st.keyTail = cfg.key_tail || '';
    st.key = '';
    keyIn.value = '';
    st.clear = false;
    syncInputs();
    renderAll();
    loadCatalog();
  };

  const setBusy = (b, what = '') => {
    st.busy = b;
    q('.agent-save').disabled = q('.agent-test').disabled = b;
    q('.agent-save').textContent = b && what === 'save' ? T('Saving…') : T('Save');
    q('.agent-test').textContent = b && what === 'test' ? T('Testing…') : T('Test on board');
    q('.agent-note').textContent = b ? T(what === 'test' ? 'Testing on the board — it takes a few seconds…' : 'Saving and sending to the board…')
      : T('Save also sends the settings to the board over USB.');
  };

  const submit = async (test) => {
    if (st.busy) return;
    const body = {
      provider: st.provider, url: (st.url || '').trim(), stt: (st.stt || '').trim(), llm: (st.llm || '').trim(),
      tts: (st.tts || '').trim(), voice: (st.voice || '').trim(), fmt: st.fmt, apply: true,
    };
    if (st.key.trim()) body.key = st.key.trim();
    if (st.clear) body.clear_key = true;
    if (test) body.test = true;
    const port = (($('board-port') && $('board-port').value) || '').replace(/^wifi:.*$/, '');
    if (port) body.port = port;
    setBusy(true, test ? 'test' : 'save');
    showRes('', '');
    try {
      const r = await fetch('/api/agent', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
      const j = await r.json().catch(() => ({}));
      if (!r.ok) {
        showRes('bad', T(j.error || 'Could not save it'));
        return;
      }
      applyConfig(j.config || {});
      const ap = j.applied || {};
      let msg, cls = 'ok';
      if (ap.ok) msg = T('Saved and sent to the board{0}.', ap.port ? ' (' + ap.port + ')' : '');
      else {
        cls = 'warn';
        msg = T('Saved on this computer. Board: {0}', T(ap.error || 'not updated'));
      }
      if (test && ap.ok) {
        const t = j.test || {};
        if (t.ok) {
          const line = (t.lines || []).find((l) => l.startsWith('agent: answer:'));
          msg += '\n' + (line ? T('Board answered: {0}', line.slice('agent: answer:'.length).trim()) : T('The board completed the test.'));
        } else {
          cls = 'bad';
          msg += '\n' + T('Board test failed: {0}', T(t.error || 'no answer'));
        }
      }
      showRes(cls, msg);
    } catch (e) {
      showRes('bad', T('PopkaStudio is not running'));
    } finally {
      setBusy(false);
    }
  };
  q('.agent-save').onclick = () => submit(false);
  q('.agent-test').onclick = () => submit(true);

  // ---------- tabs ----------
  let tab = 'settings';
  const setTab = (t) => {
    tab = t;
    ov.querySelectorAll('.agent-tabs button').forEach((b) => {
      const on = b.dataset.tab === t;
      b.classList.toggle('on', on);
      b.setAttribute('aria-selected', String(on));
    });
    ov.querySelectorAll('.agent-pane').forEach((p) => { p.hidden = p.dataset.pane !== t; });
    if (t === 'sessions') loadSessions();
    if (t === 'memory') loadMemory();
  };
  ov.querySelectorAll('.agent-tabs button').forEach((b) => { b.onclick = () => setTab(b.dataset.tab); });
  const boardPort = () => {
    const v = ($('board-port') && $('board-port').value) || '';
    return /^wifi:/.test(v) ? '' : v;
  };
  const fmtUsd = (v) => {
    const n = Number(v) || 0;
    if (n <= 0) return '$0';
    if (n < 0.00001) return '<$0.00001';
    if (n < 0.001) return '$' + n.toFixed(5);
    return '$' + n.toFixed(4);
  };
  const fmtWhen = (ts) => {
    if (!ts || ts < 1700000000) return '';
    const d = new Date(ts * 1000);
    return d.toLocaleString(RU ? 'ru-RU' : 'en-GB', { day: 'numeric', month: 'short', hour: '2-digit', minute: '2-digit' });
  };

  // ---------- sessions ----------
  const ses = { list: [], current: null, busy: false };
  const sres = (kind, text) => {
    const r = q('.agent-sres');
    r.hidden = !text;
    r.className = 'agent-res agent-sres' + (kind ? ' ' + kind : '');
    r.textContent = text || '';
  };
  const renderSessionList = () => {
    const ul = q('.agent-sess-list');
    if (!ses.list.length) {
      ul.replaceChildren(el('li', 'agent-sess-empty', T('No sessions yet — ask the assistant on the watch')));
      return;
    }
    ul.replaceChildren(...ses.list.map((ss) => {
      const li = el('li', 'agent-sess-item' + (ss.id === ses.current ? ' on' : ''));
      const top = el('div', 'ss-top');
      top.append(el('b', 'ss-title', ss.title || T('Session {0}', ss.id)));
      if (ss.active) top.append(el('span', 'ss-active', T('Active')));
      top.append(el('span', 'ss-cost', fmtUsd(ss.cost)));
      const meta = el('div', 'ss-meta', T('{0} messages', ss.nmsgs) + (fmtWhen(ss.updated) ? ' · ' + fmtWhen(ss.updated) : ''));
      li.append(top, meta);
      li.onclick = () => { ses.current = ss.id; renderSessionList(); loadSessionDetail(ss.id); };
      return li;
    }));
  };
  const renderSessionDetail = () => {
    const box = q('.agent-sess-detail');
    if (!ses.detail) {
      box.replaceChildren(el('div', 'agent-sess-empty', T('Pick a session')));
      return;
    }
    const d = ses.detail;
    const head = el('div', 'ss-detail-head');
    const title = el('div', 'ss-detail-title');
    title.append(el('b', '', d.title || T('Session {0}', d.id)));
    if (d.active) title.append(el('span', 'ss-active', T('Active')));
    title.append(el('span', 'ss-cost', fmtUsd(d.cost)));
    const meta = el('div', 'ss-meta', T('{0} messages', d.nmsgs) + (fmtWhen(d.updated) ? ' · ' + fmtWhen(d.updated) : ''));
    const actions = el('div', 'ss-actions');
    if (!d.active) {
      const use = el('button', 'ghost small', T('Make active'));
      use.type = 'button';
      use.onclick = () => sessionAction('use', d.id);
      actions.append(use);
    }
    const del = el('button', 'ghost small danger', T('Delete'));
    del.type = 'button';
    del.onclick = () => {
      if (!window.confirm(T('Delete this session?'))) return;
      sessionAction('delete', d.id);
    };
    actions.append(del);
    head.append(title, meta, actions);
    const msgs = el('div', 'ss-msgs');
    if (!d.messages.length) msgs.append(el('div', 'agent-sess-empty', T('Empty session')));
    for (const m of d.messages) {
      const row = el('div', 'ss-msg ' + m.role);
      const mh = el('div', 'ss-msg-h');
      mh.append(el('span', 'ss-role', T(m.role === 'assistant' ? 'Assistant' : 'You')));
      if (fmtWhen(m.ts)) mh.append(el('span', 'ss-when', fmtWhen(m.ts)));
      if (m.cost > 0) mh.append(el('span', 'ss-msg-cost', fmtUsd(m.cost)));
      row.append(mh, el('div', 'ss-msg-text', m.text));
      msgs.append(row);
    }
    box.replaceChildren(head, msgs);
  };
  const loadSessionDetail = async (id) => {
    try {
      const r = await fetch('/api/agent/session?' + new URLSearchParams({ id: String(id), port: boardPort() }));
      const j = await r.json();
      if (!r.ok || j.error) { sres('warn', T(j.error || 'No such session')); ses.detail = null; renderSessionDetail(); return; }
      ses.current = id;
      ses.detail = j;
      sres('', '');
      renderSessionList();
      renderSessionDetail();
    } catch (e) { sres('bad', T('PopkaStudio is not running')); }
  };
  const loadSessions = async (note) => {
    if (ses.busy) return;
    ses.busy = true;
    if (!note) sres('', '');
    try {
      const r = await fetch('/api/agent/sessions?' + new URLSearchParams({ port: boardPort() }));
      const j = await r.json();
      if (!r.ok || j.error) { sres('warn', T(j.error || 'No board on USB')); ses.busy = false; return; }
      ses.list = j.sessions || [];
      if (!ses.current || !ses.list.some((x) => x.id === ses.current)) ses.current = ses.list.length ? ses.list[0].id : null;
      renderSessionList();
      if (ses.current) await loadSessionDetail(ses.current);
      else { ses.detail = null; renderSessionDetail(); }
      if (note) sres('ok', note);
    } catch (e) { sres('bad', T('PopkaStudio is not running')); }
    ses.busy = false;
  };
  const sessionAction = async (action, id) => {
    try {
      const r = await fetch('/api/agent/sessions', { method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ action, id, port: boardPort() }) });
      const j = await r.json();
      if (!r.ok || j.error) { sres('warn', T(j.error || 'Could not do it')); return; }
      if (action === 'new') {
        const fresh = (j.sessions || []).slice().sort((a, b) => b.id - a.id)[0];
        ses.current = fresh ? fresh.id : null;
        loadSessions(T('New session created on the board'));
      } else {
        if (action === 'delete' && ses.current === id) ses.current = null;
        loadSessions(T(action === 'use' ? 'Active session changed' : 'Session deleted'));
      }
    } catch (e) { sres('bad', T('PopkaStudio is not running')); }
  };
  q('.agent-sess-new').onclick = () => sessionAction('new');
  q('.agent-sess-refresh').onclick = () => loadSessions();

  // ---------- memory ----------
  const memArea = q('.agent-mem-text');
  const mres = (kind, text) => {
    const r = q('.agent-mres');
    r.hidden = !text;
    r.className = 'agent-res agent-mres' + (kind ? ' ' + kind : '');
    r.textContent = text || '';
  };
  const memCount = () => {
    const n = new TextEncoder().encode(memArea.value).length;
    q('.agent-mem-count').textContent = `${n} / 1200`;
    q('.agent-mem-count').classList.toggle('over', n > 1200);
  };
  memArea.oninput = memCount;
  const loadMemory = async () => {
    try {
      const r = await fetch('/api/agent/memory?' + new URLSearchParams({ port: boardPort() }));
      const j = await r.json();
      if (!r.ok || j.error) { mres('warn', T(j.error || 'No board on USB')); return; }
      memArea.value = j.text || '';
      memCount();
      mres('', '');
    } catch (e) { mres('bad', T('PopkaStudio is not running')); }
  };
  q('.agent-mem-reload').onclick = loadMemory;
  q('.agent-mem-save').onclick = async () => {
    const text = memArea.value;
    if (new TextEncoder().encode(text).length > 1200) { mres('bad', T('Memory is too long (max 1200 bytes)')); return; }
    q('.agent-mem-save').disabled = true;
    mres('', '');
    try {
      const r = await fetch('/api/agent/memory', { method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ text, port: boardPort() }) });
      const j = await r.json();
      if (!r.ok || j.error) { mres('bad', T(j.error || 'Could not save it')); return; }
      memArea.value = j.text || text;
      memCount();
      mres('ok', T('Memory saved to the board.'));
    } catch (e) { mres('bad', T('PopkaStudio is not running')); }
    finally { q('.agent-mem-save').disabled = false; }
  };

  renderAll();
  fetch('/api/agent').then((r) => r.json()).then((j) => {
    st.presets = j.presets || [];
    applyConfig(j.config || {});
  }).catch(() => showRes('bad', T('PopkaStudio is not running')));
  if (initialTab !== 'settings') setTab(initialTab);
  open = { ov, setTab };
  q('.agent-win').focus();
  return open;
}

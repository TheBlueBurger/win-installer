// Example web UI for SetupBuilder. Everything setup knows is in setup.info;
// actions go through setup.* (see docs\webui.md in the SetupBuilder folder).
'use strict';

const S = window.setup;
const info = S.info;
const $ = (id) => document.getElementById(id);

function el(tag, props = {}, ...children) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(props)) {
    if (k === 'class') e.className = v;
    else if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else e[k] = v;
  }
  for (const c of children) if (c != null) e.append(c);
  return e;
}
// License/info files are often hard-wrapped at ~80 columns; join such
// paragraphs so they wrap to the box width. Short lines and lists are kept.
function reflow(text) {
  return text.replace(/\r/g, '').split(/\n{2,}/).map((par) => {
    const lines = par.split('\n');
    const wrapped = lines.length > 1 &&
      lines.slice(0, -1).every((l) => l.trim().length >= 40) &&
      !lines.some((l) => /^\s*([-*•]|\d+[.)])\s/.test(l));
    return wrapped ? lines.map((l) => l.trim()).join(' ') : par;
  }).join('\n\n');
}
const h2 = (t) => el('h2', { textContent: t });
const p = (t, cls = '') => el('p', { textContent: t, class: cls });

function checkbox(text, checked, onChange) {
  const input = el('input', { type: 'checkbox', checked, onchange: () => onChange(input.checked) });
  return el('label', { class: 'check' }, input, el('span', { textContent: text }));
}

// ---- Modal confirmation ---------------------------------------------------
function confirmBox(title, text) {
  return new Promise((resolve) => {
    $('modal-title').textContent = title;
    $('modal-text').textContent = text;
    $('modal').hidden = false;
    $('modal-no').focus();
    const done = (v) => {
      $('modal').hidden = true;
      $('modal-yes').onclick = $('modal-no').onclick = null;
      resolve(v);
    };
    $('modal-yes').onclick = () => done(true);
    $('modal-no').onclick = () => done(false);
  });
}

// ---- State ------------------------------------------------------------------
const state = {
  dir: info.installDir,
  accepted: false,
  tasks: new Set(info.tasks.filter((t) => t.checked).map((t) => t.id)),
  run: new Set(info.postInstall.filter((r) => r.checked).map((r) => r.id)),
  // Components (here only the .setup file association) are offered as tasks.
  // `checked` is the remembered choice on an update.
  components: new Set(info.components.filter((c) => c.checked || c.fixed).map((c) => c.name)),
  installing: false,
  noReturn: false,
  result: null,
};

const optionalComponents = info.components.filter((c) => !c.fixed);

const steps = [
  { id: 'welcome', title: 'Welcome' },
  info.license && { id: 'license', title: 'License agreement' },
  info.info && { id: 'info', title: 'Information' },
  info.allowChangeDir && { id: 'dir', title: 'Install location' },
  (info.tasks.length > 0 || optionalComponents.length > 0) && { id: 'tasks', title: 'Additional tasks' },
  { id: 'ready', title: 'Ready to install' },
  { id: 'install', title: 'Installing' },
  { id: 'finish', title: 'Finish' },
].filter(Boolean);
let current = 0;
const stepId = () => steps[current].id;

// ---- Pages --------------------------------------------------------------------
let progressBar, statusLine, fileLine, dirHint;

const pages = {
  welcome: () => [
    h2(`Welcome to ${info.appName}`),
    p(`This will install ${info.appName} ${info.appVersion} on your computer.`),
    p('It is recommended that you close all other applications before continuing.'),
    p(`Disk space required: ${info.requiredText}`, 'muted'),
  ],

  license: () => [
    h2('License agreement'),
    p('Please read the following license agreement. You must accept it to continue.', 'muted'),
    el('div', { class: 'doc', tabIndex: 0, textContent: reflow(info.license.text) }),
    checkbox('I accept the terms of the license agreement', state.accepted, (v) => { state.accepted = v; updateFooter(); }),
  ],

  info: () => [
    h2('Information'),
    p('Please read the following important information before continuing.', 'muted'),
    el('div', { class: 'doc', tabIndex: 0, textContent: reflow(info.info.text) }),
  ],

  dir: () => {
    const input = el('input', { type: 'text', value: state.dir, spellcheck: false,
      oninput: () => { state.dir = input.value; validateSoon(); } });
    const browse = el('button', { type: 'button', textContent: 'Browse…', class: 'secondary',
      onclick: async () => {
        const picked = await S.browseForFolder(state.dir);
        if (picked) { state.dir = input.value = picked; validateSoon(0); }
      } });
    dirHint = el('div', { class: 'hint muted' });
    validateSoon(0);
    return [
      h2('Choose install location'),
      p(`Setup will install ${info.appName} into the following folder.`, 'muted'),
      el('div', { class: 'row' }, input, browse),
      dirHint,
    ];
  },

  tasks: () => [
    h2('Additional tasks'),
    p('Select the additional tasks you would like Setup to perform.', 'muted'),
    ...optionalComponents.map((c) => checkbox(c.text, state.components.has(c.name),
      (v) => { v ? state.components.add(c.name) : state.components.delete(c.name); })),
    ...info.tasks.map((t) => checkbox(t.text, state.tasks.has(t.id), (v) => { v ? state.tasks.add(t.id) : state.tasks.delete(t.id); })),
  ],

  ready: () => {
    const items = [['Install location', state.dir]];
    if (info.installed && info.installed.version) items.unshift(['Installed version', info.installed.version]);
    const chosen = [...optionalComponents.filter((c) => state.components.has(c.name)).map((c) => c.text),
                    ...info.tasks.filter((t) => state.tasks.has(t.id)).map((t) => t.text)];
    if (chosen.length) items.push(['Additional tasks', chosen.join('\n')]);
    items.push(['Disk space required', info.requiredText]);
    return [
      h2(installVerb === 'Update' ? 'Ready to update' : 'Ready to install'),
      p(`Click ${installVerb} to begin, or Back to review your settings.`, 'muted'),
      el('ul', { class: 'summary' }, ...items.map(([label, value]) =>
        el('li', {}, el('span', { class: 'label', textContent: label }), el('span', { class: 'value', textContent: value })))),
    ];
  },

  install: () => {
    progressBar = el('div', { class: 'bar indeterminate' }, el('div'));
    statusLine = p('Preparing to install…');
    fileLine = el('div', { class: 'file' });
    return [h2(`Installing ${info.appName}`), p('Please wait while Setup installs the application.', 'muted'),
            progressBar, statusLine, fileLine];
  },

  finish: () => {
    const r = state.result || {};
    if (!r.success) {
      return [h2('Setup was not completed'), p(r.error || 'Setup could not install the application.', 'error'),
              p('Any changes Setup made have been undone.', 'muted')];
    }
    const out = [h2('Installation complete'), p(`${info.appName} has been installed on your computer.`, 'success')];
    if (r.warnings && r.warnings.length) out.push(p('Some steps reported problems:\n' + r.warnings.join('\n'), 'muted'));
    out.push(...info.postInstall.map((x) => checkbox(x.text, state.run.has(x.id), (v) => { v ? state.run.add(x.id) : state.run.delete(x.id); })));
    return out;
  },
};

// Over an existing installation the button says Update or Reinstall (setup.info.installed).
const installVerb = !info.installed ? 'Install'
  : info.installed.relation === 'upgrade' ? 'Update' : info.installed.relation === 'same' ? 'Reinstall' : 'Install';

// Folder validation as the user types (free space, invalid paths, ...).
let validateTimer, lastCheck = null;
function validateSoon(delay = 250) {
  clearTimeout(validateTimer);
  validateTimer = setTimeout(async () => {
    const want = state.dir;
    const res = await S.validateDir(want);
    if (want !== state.dir || !dirHint) return;
    lastCheck = res;
    dirHint.className = 'hint ' + (res.ok ? 'muted' : 'error');
    dirHint.textContent = res.ok
      ? `Requires ${info.requiredText}` + (res.freeText ? ` · ${res.freeText} free on this drive` : '')
      : res.error;
  }, delay);
}

// ---- Rendering & navigation ---------------------------------------------------------
function render() {
  $('steps').replaceChildren(...steps.filter((s) => s.id !== 'install').map((s) => {
    const idx = steps.indexOf(s);
    return el('li', { textContent: s.title, class: idx < current ? 'done' : idx === current ? 'current' : '' });
  }));
  const page = $('page');
  page.replaceChildren(...pages[stepId()]());
  page.style.animation = 'none'; void page.offsetWidth; page.style.animation = '';
  updateFooter();
  const focusable = page.querySelector('input, .doc');
  (focusable || $('next')).focus();
}

function updateFooter() {
  const id = stepId();
  const back = $('back'), next = $('next'), cancel = $('cancel');
  back.hidden = id === 'welcome' || id === 'install' || id === 'finish';
  cancel.hidden = id === 'finish';
  cancel.disabled = state.noReturn;
  next.hidden = id === 'install';
  next.disabled = id === 'license' && !state.accepted;
  next.textContent = id === 'ready' ? installVerb : id === 'finish' ? (state.result && state.result.success ? 'Finish' : 'Close') : 'Next';
}

async function goNext() {
  const id = stepId();
  if (id === 'dir') {
    const res = await S.validateDir(state.dir);
    if (!res.ok) { dirHint.className = 'hint error'; dirHint.textContent = res.error; return; }
    if (res.existsNonEmpty && !(await confirmBox('Folder already exists',
        `The folder\n${res.dir}\nalready contains files. Install there anyway?`))) return;
    state.dir = res.dir;
  }
  if (id === 'ready') return startInstall();
  if (id === 'finish') return S.finish({ run: [...state.run] });
  current++;
  render();
}

// An older SetupBuilder that is still running would lock its files; ask it to
// close (it prompts to save unsaved projects) before installing over it.
const APP_EXE = 'SetupBuilder.exe';
async function isAppRunning() {
  const r = await S.exec({ file: '{sys}\\tasklist.exe', args: `/fi "imagename eq ${APP_EXE}" /fo csv /nh`, capture: true, timeout: 10000 });
  return r.ok && r.output.toLowerCase().includes(`"${APP_EXE.toLowerCase()}"`);
}
async function closeRunningApp() {
  if (!(await isAppRunning())) return true;
  if (!(await confirmBox(`${info.appName} is running`,
      `${info.appName} must be closed before it can be updated. Close it now? You will be asked to save any open projects.`))) return false;
  await S.exec({ file: '{sys}\\taskkill.exe', args: `/im ${APP_EXE}`, capture: true, timeout: 15000 });
  for (let i = 0; i < 60 && await isAppRunning(); i++) await new Promise((r) => setTimeout(r, 500));
  if (await isAppRunning()) { await confirmBox('Still running', `Please close ${info.appName} and click Install again.`); return false; }
  return true;
}

async function startInstall() {
  $('next').disabled = true;
  if (!(await closeRunningApp())) { $('next').disabled = false; return; }
  const res = await S.install({ dir: state.dir, tasks: [...state.tasks], components: [...state.components] });
  if (!res.ok) {
    await confirmBox('Cannot install', res.error);
    $('next').disabled = false;
    return;
  }
  state.installing = true;
  current = steps.findIndex((s) => s.id === 'install');
  render();
}

async function requestExit() {
  if (stepId() === 'finish') return S.close();
  if (state.installing) {
    if (state.noReturn) return;
    if (await confirmBox('Cancel installation?', 'Setup will undo the changes it has made so far.')) S.cancel();
    return;
  }
  if (await confirmBox('Exit Setup?', `${info.appName} has not been installed. You can run Setup again later.`)) S.close();
}

$('next').onclick = goNext;
$('back').onclick = () => { if (current > 0) { current--; render(); } };
$('cancel').onclick = requestExit;
document.addEventListener('keydown', (e) => {
  if (!$('modal').hidden) {
    if (e.key === 'Escape') $('modal-no').click();
    return;
  }
  if (e.key === 'Escape') { e.preventDefault(); requestExit(); }
  if (e.key === 'Enter' && e.target.tagName !== 'BUTTON' && !$('next').disabled && !$('next').hidden) {
    // preventDefault stops this same key press from also activating the
    // button that receives focus on the next page.
    e.preventDefault();
    goNext();
  }
});

// ---- Events from setup -----------------------------------------------------------------
S.on('progress', (d) => {
  if (!progressBar) return;
  progressBar.classList.toggle('indeterminate', d.indeterminate);
  if (!d.indeterminate) progressBar.firstChild.style.width = d.percent + '%';
});
S.on('status', (d) => { if (statusLine) statusLine.textContent = d.text; });
S.on('file', (d) => { if (fileLine) fileLine.textContent = d.text; });
S.on('noreturn', () => { state.noReturn = true; updateFooter(); });
S.on('done', (d) => {
  state.installing = false;
  state.result = d;
  // Cancelled in the files-in-use dialog: nothing changed, so let the user try again.
  if (d.canRetry) { current = steps.findIndex((s) => s.id === 'ready'); return render(); }
  if (d.cancelled) return S.close();
  current = steps.findIndex((s) => s.id === 'finish');
  render();
});
S.on('closerequest', requestExit);   // the window's X button

// ---- Start -------------------------------------------------------------------------------
document.documentElement.style.setProperty('--accent', info.wizardColor);
document.title = `Setup - ${info.appName}`;
$('app-name').textContent = info.appName;
$('app-version').textContent = `Version ${info.appVersion}`;
$('publisher').textContent = info.publisher;
render();

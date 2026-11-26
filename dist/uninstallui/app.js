// Example uninstaller UI for SetupBuilder (UninstallCustomUI=uninstallui).
// Shows how a page can run commands (setup.exec), resolve paths
// (setup.expand / setup.pathExists) and remove extra data (setup.deletePath)
// before calling setup.uninstall().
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
const h2 = (t) => el('h2', { textContent: t });
const p = (t, cls = '') => el('p', { textContent: t, class: cls });
function checkbox(text, checked, onChange) {
  const input = el('input', { type: 'checkbox', checked, onchange: () => onChange(input.checked) });
  return el('label', { class: 'check' }, input, el('span', { textContent: text }));
}

// Installers built from the bundled examples are not part of the installation,
// so the uninstaller offers to remove them. SetupBuilder may have unsaved
// projects open, so it is asked to close (not killed) before removal.
const DATA_DIRS = ['{app}\\Examples\\Output'];
const DATA_LABEL = 'Also delete installers built from the examples';
const APP_EXE = 'SetupBuilder.exe';
const GRACEFUL_CLOSE = true;

const state = {
  step: 'confirm',      // confirm -> removing -> done
  running: false,       // is the app currently running?
  dataDirs: [],         // existing user-data folders
  removeData: false,
  result: null,
  busy: false,
};
const STEPS = [['confirm', 'Confirm'], ['removing', 'Remove'], ['done', 'Done']];
let progressBar, statusLine, fileLine;

// ---- Checks using setup.exec / setup.pathExists -------------------------------------------
async function isAppRunning() {
  const r = await S.exec({ file: '{sys}\\tasklist.exe', args: `/fi "imagename eq ${APP_EXE}" /fo csv /nh`, capture: true, timeout: 10000 });
  return r.ok && r.output.toLowerCase().includes(`"${APP_EXE.toLowerCase()}"`);
}

async function findDataDirs() {
  const found = [];
  for (const d of DATA_DIRS) {
    const r = await S.pathExists(d);
    if (r.exists && r.isDir) found.push(r.path);
  }
  return found;
}

// ---- Pages ------------------------------------------------------------------------------------
const pages = {
  confirm: () => {
    const out = [
      h2(`Uninstall ${info.appName}`),
      p(`This will remove ${info.appName} ${info.appVersion} from your computer.`),
      el('ul', { class: 'summary' }, el('li', {},
        el('span', { class: 'label', textContent: 'Installed in' }),
        el('span', { class: 'value', textContent: info.installDir }))),
    ];
    if (state.running) out.push(p(GRACEFUL_CLOSE
      ? `${info.appName} is running. It will be asked to close; save any open projects when prompted.`
      : `${info.appName} is running. It will be closed before it is removed.`, 'error'));
    if (state.dataDirs.length) {
      out.push(checkbox(DATA_LABEL, state.removeData, (v) => { state.removeData = v; }));
      out.push(p(state.dataDirs.join('\n'), 'muted file'));
    }
    return out;
  },
  removing: () => {
    progressBar = el('div', { class: 'bar indeterminate' }, el('div'));
    statusLine = p('Preparing…');
    fileLine = el('div', { class: 'file' });
    return [h2(`Removing ${info.appName}`), p('Please wait while the application is removed.', 'muted'), progressBar, statusLine, fileLine];
  },
  done: () => {
    const r = state.result || {};
    if (r.success) return [h2('Uninstall complete'), p(`${info.appName} was removed from your computer.`, 'success')];
    return [h2('Uninstall finished with problems'), p(r.error || 'Some items could not be removed.', 'error'),
            el('div', { class: 'doc', textContent: (r.failed || []).join('\n') })];
  },
};

function render() {
  const idx = STEPS.findIndex(([id]) => id === state.step);
  $('steps').replaceChildren(...STEPS.map(([, title], i) =>
    el('li', { textContent: title, class: i < idx ? 'done' : i === idx ? 'current' : '' })));
  $('page').replaceChildren(...pages[state.step]());
  $('cancel').hidden = state.step !== 'confirm';
  $('next').hidden = state.step === 'removing';
  $('next').textContent = state.step === 'done' ? 'Close' : 'Uninstall';
  $('next').disabled = state.busy;
  $('next').focus();
}

// ---- Actions -------------------------------------------------------------------------------
async function uninstall() {
  state.busy = true;
  state.step = 'removing';
  render();
  if (await isAppRunning()) {
    statusLine.textContent = `Closing ${info.appName}…`;
    const r = await S.exec({ file: '{sys}\\taskkill.exe', args: `/im ${APP_EXE}` + (GRACEFUL_CLOSE ? '' : ' /f'), capture: true, timeout: 15000 });
    S.log(`taskkill exit ${r.exitCode}: ${r.output.trim()}`);
    // Give the app time to close (it may ask the user to save first).
    for (let i = 0; i < 60 && await isAppRunning(); i++) {
      statusLine.textContent = `Waiting for ${info.appName} to close… (save your work if asked)`;
      await new Promise((res) => setTimeout(res, 500));
    }
    if (await isAppRunning()) {
      state.busy = false;
      state.result = { success: false, error: `${info.appName} is still running. Close it and run the uninstaller again. Nothing was removed.` };
      state.step = 'done';
      return render();
    }
  }
  if (state.removeData) {
    statusLine.textContent = 'Deleting settings and data…';
    for (const d of state.dataDirs) {
      const r = await S.deletePath(d, { recursive: true });
      if (!r.ok) S.log(`could not delete ${d}: ${r.error}`);
    }
  }
  const r = await S.uninstall();   // progress/status/file/done events follow
  if (!r.ok) { state.result = { success: false, error: r.error }; state.step = 'done'; render(); }
}

$('next').onclick = () => (state.step === 'confirm' ? uninstall() : S.close());
$('cancel').onclick = () => S.close();
document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape' && state.step !== 'removing') { e.preventDefault(); S.close(); }
});

S.on('progress', (d) => {
  if (!progressBar) return;
  progressBar.classList.toggle('indeterminate', d.indeterminate);
  if (!d.indeterminate) progressBar.firstChild.style.width = d.percent + '%';
});
S.on('status', (d) => { if (statusLine) statusLine.textContent = d.text; });
S.on('file', (d) => { if (fileLine) fileLine.textContent = d.text; });
S.on('done', (d) => { state.result = d; state.busy = false; state.step = 'done'; render(); });
S.on('closerequest', () => { if (state.step !== 'removing') S.close(); });

// ---- Start ---------------------------------------------------------------------------------
document.documentElement.style.setProperty('--accent', info.wizardColor);
document.title = `${info.appName} Uninstall`;
$('app-name').textContent = info.appName;
$('app-version').textContent = `Version ${info.appVersion}`;
$('publisher').textContent = info.publisher;
state.busy = true;
render();
Promise.all([isAppRunning(), findDataDirs()]).then(([running, dirs]) => {
  state.running = running;
  state.dataDirs = dirs;
  state.busy = false;
  render();
});

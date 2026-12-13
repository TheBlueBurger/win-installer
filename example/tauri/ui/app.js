// Installer and uninstaller for a Tauri app (SetupBuilder web UI, API version 4).
// The guide is docs\tauri.md.
'use strict';

// ---- yours ------------------------------------------------------------------------------
const APP = {
  exe: 'myapp.exe',
  identifier: 'com.example.myapp',  // tauri.conf.json: the app's data folders have this name
  programFiles: '{pf}\\My App',     // DefaultDirName, for everyone
  // How Tauri's own installers registered the app (look in Settings > Apps):
  // the product name, and the publisher (by default the identifier's second part).
  oldName: 'My App',
  oldPublisher: 'example',
};

const S = window.setup;
const info = S.info;
const name = info.appName;
const ARP = 'Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall';

// ---- small helpers -------------------------------------------------------------------------
const $ = (id) => document.getElementById(id);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
function el(tag, props = {}, ...kids) {
  const e = Object.assign(document.createElement(tag), props);
  e.append(...kids.flat().filter(Boolean));
  return e;
}
const button = (text, onclick, className = '') => el('button', { type: 'button', textContent: text, onclick, className });
const show = (...kids) => $('view').replaceChildren(el('div', { className: 'stage' }, ...kids));

// With /S and /P the page starts without a window. Anything that needs a person
// shows it first; where nobody could see it (a service), setup gives up.
let visible = !info.unattended;
async function reveal() {
  if (visible) return;
  visible = await S.show();
  if (visible) return;
  S.log('An answer is needed, but no window can be shown here');
  S.close({ exitCode: 1 });
  await new Promise(() => {});
}

async function ask(title, text, yes = 'OK', no = 'Cancel') {
  await reveal();
  const d = $('ask');
  $('ask-title').textContent = title;
  $('ask-text').textContent = text;
  $('ask-yes').textContent = yes;
  $('ask-no').textContent = no || '';
  $('ask-no').hidden = !no;
  return new Promise((resolve) => {
    $('ask-yes').onclick = () => d.close('yes');
    $('ask-no').onclick = () => d.close('no');
    d.returnValue = 'no';  // Escape
    d.onclose = () => resolve(d.returnValue === 'yes');
    d.showModal();
  });
}

async function appIsOpen() {
  const r = await S.exec({ file: '{sys}\\tasklist.exe', args: `/fi "imagename eq ${APP.exe}" /fo csv /nh`, capture: true, timeout: 10000 });
  return r.ok && r.output.toLowerCase().includes(`"${APP.exe.toLowerCase()}"`);
}

// ---- copies that Tauri's own installers made ---------------------------------------------------
// They know nothing about this setup, so it takes their copy over, in the same
// folder. The app's data is in other folders and stays.
//   setup.exe (NSIS): the new files replace the old ones (setup puts those back if
//              that fails), then only its entry in Settings > Apps has to go.
//   MSI:       Windows Installer keeps track of it, so it must be uninstalled, and
//              that deletes the program: it goes first, then the new copy comes.
// A copy in another folder than the new one is uninstalled afterwards.
const path = (p) => (p || '').replace(/\\+$/, '').toLowerCase();
const takesOver = (o) => !!o.dir && path(o.dir) === path(inst.dir);
async function findOld() {
  const read = async (root, key) => {
    const get = async (value) => {
      const r = await S.getRegistryValue({ root, key, name: value });
      return r.ok && r.exists && typeof r.data === 'string' ? r.data.trim() : '';
    };
    return { name: await get('DisplayName'), publisher: await get('Publisher'), version: await get('DisplayVersion'), uninstall: await get('UninstallString'),
             dir: (await get('InstallLocation')).replace(/"/g, '') };
  };
  const ours = (x) => x.name === APP.oldName && x.publisher === APP.oldPublisher;
  const found = [];

  // setup.exe (NSIS), installed for the current user
  const nsis = await read('HKCU', `${ARP}\\${APP.oldName}`);
  if (ours(nsis) && nsis.uninstall) found.push({ kind: 'nsis', version: nsis.version, dir: nsis.dir, program: nsis.uninstall.replace(/^"([^"]*)".*$/, '$1') });

  // MSI, installed for everyone. Its key is the product code, different in every version.
  const q = await S.exec({ file: '{sys}\\reg.exe', args: `query HKLM\\${ARP} /s /f "${APP.oldName}" /d /e /reg:64`, capture: true, timeout: 15000 });
  for (const code of new Set((q.output || '').match(/\{[0-9A-F]{8}(?:-[0-9A-F]{4}){3}-[0-9A-F]{12}\}/gi) || [])) {
    const msi = await read('HKLM', `${ARP}\\${code}`);
    if (ours(msi) && /msiexec/i.test(msi.uninstall)) found.push({ kind: 'msi', version: msi.version, dir: msi.dir, code });
  }
  return found;
}

// The new copy has replaced a setup.exe copy's files: delete what it registered.
async function forgetOld() {
  for (const key of [`${ARP}\\${APP.oldName}`, `Software\\${APP.oldPublisher}\\${APP.oldName}`])
    await S.exec({ file: '{sys}\\reg.exe', args: `delete "HKCU\\${key}" /f`, capture: true, timeout: 15000 });
  // Its desktop shortcut still works, but is ours only if it was asked for.
  if (!inst.tasks.size) await S.deletePath(`{desktop}\\${name}.lnk`).catch(() => {});
  const r = await S.getRegistryValue({ root: 'HKCU', key: `${ARP}\\${APP.oldName}`, name: 'UninstallString' });
  return r.exists ? 'Its entry couldn’t be deleted.' : null;
}

// Uninstalls an old copy. Returns an error text, or null.
async function removeOld(old) {
  if (old.kind === 'msi') {
    if (!info.elevated) await reveal();  // Windows is about to ask for permission
    const r = await S.exec({ file: '{sys}\\msiexec.exe', args: `/x ${old.code} /qn /norestart`, elevate: true });
    // For everyone, its desktop shortcut had the same place as ours, and went with it.
    const lnk = `${name}.lnk`;
    if (r.ok && info.scope === 'global' && inst.tasks.size && !(await S.pathExists(`{commondesktop}\\${lnk}`)).exists)
      await S.exec({ file: '{sys}\\cmd.exe', args: `/c copy /y "{commonprograms}\\${lnk}" "{commondesktop}\\${lnk}"` });
    old.restart = r.exitCode === 1641 || r.exitCode === 3010;  // Windows deletes its files at the next start
    return r.ok && [0, 1605, 1614, 1641, 3010].includes(r.exitCode) ? null : 'Windows didn’t get permission to remove it.';
  }
  // asUser: users can change that folder, so its uninstaller never gets administrator rights.
  const r = await S.exec({ file: old.program, args: '/S', asUser: true });
  for (let i = 0; r.ok && i < 60; i++) {  // it goes on in a copy of itself: wait until it is done
    if (!(await S.pathExists(old.program)).exists) return null;
    await sleep(500);
  }
  return 'Its uninstaller didn’t finish.';
}

// =============================================================================================
// Install
// =============================================================================================
const inst = {
  scope: info.scope,  // 'user' or 'global'
  dir: info.installDir,
  dirs: { user: info.installDir, global: info.installDir },
  tasks: new Set(info.tasks.filter((t) => t.checked).map((t) => t.id)),
  old: [],
  auto: false,        // /S or /P: goes through by itself
  busy: false, copying: false, noReturn: false,
  steps: [], note: '',
  after: [],          // old copies to deal with once the new one is in
  oldGone: false,     // the MSI had to go first, so there is no way back
};
let bar;

// The folders to use: where the old copy for the same people is.
async function planFolders() {
  if (info.installed || path(info.installDir) !== path(info.defaultDir)) return;  // updates stay, and /DIR= decides
  const pf = await S.expand('{pf}');
  const nsis = inst.old.find((o) => o.kind === 'nsis' && o.dir), msi = inst.old.find((o) => o.kind === 'msi' && o.dir);
  // For everyone only in Program Files: setup refuses folders that others can change.
  if (info.scope === 'global' || info.canSwitchScope) inst.dirs.global = msi && path(msi.dir).startsWith(path(pf) + '\\') ? msi.dir : await S.expand(APP.programFiles);
  if (info.scope !== 'global' && nsis) inst.dirs.user = nsis.dir;
}
const setScope = (scope) => { inst.scope = scope; inst.dir = inst.dirs[scope]; };

function welcome() {
  const have = info.installed ? info.installed.version : inst.old[0] && inst.old[0].version;
  const choice = (scope, title, text) => el('label', {},
    el('input', { type: 'radio', name: 'scope', checked: inst.scope === scope, onchange: () => setScope(scope) }),
    el('b', { textContent: title }), el('small', { textContent: text }));
  show(
    el('h1', { textContent: !have ? `Install ${name}` : have === info.appVersion ? `Set up ${name} again` : `Update ${name} to ${info.appVersion}` }),
    el('p', { textContent: have ? `You have version ${have}. Your data and settings stay as they are.` : `Version ${info.appVersion} · ${info.requiredText}` }),
    inst.note && el('p', { className: 'note', textContent: inst.note }),
    info.canSwitchScope && el('div', { className: 'scope' },
      choice('user', 'Only for me', 'No permission needed'),
      choice('global', 'For everyone', 'Windows will ask you')),
    info.tasks.map((t) => el('label', { className: 'check' },
      el('input', { type: 'checkbox', checked: inst.tasks.has(t.id), onchange: (e) => (e.target.checked ? inst.tasks.add(t.id) : inst.tasks.delete(t.id)) }),
      t.text.replace(/&/g, ''))),
    el('div', { className: 'actions' }, button(have ? 'Update' : 'Install', startInstall, 'primary'), button('Cancel', () => S.close())),
    info.license && button('License', showLicense, 'link'));
}

// LicenseFile from App.setup. "text" is plain text, also for an .rtf file.
function showLicense() {
  $('license-text').textContent = info.license.text;
  $('license').showModal();
  $('license-text').scrollTop = 0;
}

const ICON = { ok: 'M5 12.5l4.5 4.5L19 7.5', bad: 'M6.5 6.5l11 11M17.5 6.5l-11 11' };
function drawSteps() {
  return el('ol', { className: 'steps' }, inst.steps.map((s) => {
    const li = el('li', { className: `${s.state || ''} ${s.fresh ? 'fresh' : ''}` });
    if (ICON[s.state]) li.innerHTML = `<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"><path d="${ICON[s.state]}"/></svg>`;
    else li.append(el('i'));
    li.append(el('span', { textContent: s.text }));
    if (s.why) li.append(el('small', { textContent: s.why }));
    s.fresh = false;  // animated once
    return li;
  }));
}
const beat = () => sleep(visible ? 400 : 0);  // long enough to read
async function step(id, state, why) {
  Object.assign(inst.steps.find((s) => s.id === id), { state, why, fresh: true });
  document.querySelector('.steps')?.replaceWith(drawSteps());
  await beat();
}

async function startInstall() {
  if (inst.busy) return;
  inst.busy = true;
  inst.note = '';
  const back = async () => { inst.busy = inst.auto = false; await reveal(); welcome(); };

  // An update is started by the app itself, which is just closing.
  for (let i = 0; inst.auto && i < 20 && await appIsOpen(); i++) await sleep(500);
  while (await appIsOpen())
    if (!(await ask(`${name} is open`, `Save your work and close ${name}, then continue.`, 'Continue'))) return back();

  // For everyone: setup starts again with administrator rights, and its page
  // gets this object as info.state (see installer()).
  if (inst.scope === 'global' && info.scope !== 'global') {
    await reveal();
    show(el('h1', { textContent: 'Waiting for permission' }), el('p', { textContent: `Choose Yes when Windows asks, to install ${name} for everyone.` }), el('progress'));
    const r = await S.switchScope('global', { dir: inst.dir, tasks: [...inst.tasks], auto: inst.auto, old: inst.old.filter((o) => o.kind === 'nsis') });
    inst.note = r.declined ? `Nothing has changed. Without permission, ${name} can only be installed for you.` : `Setup couldn’t continue: ${r.error}`;
    return back();
  }

  // Before an MSI goes, be sure that the new copy fits.
  const check = await S.validateDir(inst.dir);
  if (!check.ok || (check.freeBytes && check.freeBytes < check.requiredBytes * 2)) {
    inst.note = check.error || 'There isn’t enough free space on this drive.';
    return back();
  }

  const first = inst.old.filter((o) => o.kind === 'msi' && takesOver(o));
  inst.after = inst.old.filter((o) => !first.includes(o));
  inst.steps = [first.length && { id: 'first', text: 'Remove the old version' },
    { id: 'copy', text: `Copy ${name} to this computer` }, { id: 'menu', text: 'Add it to the Start menu' },
    inst.after.length && { id: 'after', text: inst.after.every(takesOver) ? 'Tidy up after the old version' : 'Remove the old version' }].filter(Boolean);
  inst.steps[0].state = 'now';
  bar = el('progress');
  show(el('h1', { textContent: `Installing ${name}` }), drawSteps(), bar);

  for (const o of first) {
    const why = await removeOld(o);
    if (why) { inst.note = `${why} Nothing has changed.`; return back(); }
    inst.oldGone = true;
    inst.old = inst.old.filter((x) => x !== o);
    // Its files are still in use and go at the next start, which would hit a new program there.
    if (o.restart) inst.dir += ' (new)';
  }
  if (first.length) { await step('first', 'ok'); await step('copy', 'now'); }

  inst.copying = true;
  const r = await S.install({ dir: inst.dir, tasks: [...inst.tasks] });
  if (r.ok) return;  // goes on in installDone
  inst.copying = false;
  if (!visible && !inst.oldGone) return S.close({ exitCode: 1 });
  inst.note = r.error;
  back();
}
async function installDone(d) {
  inst.copying = false;
  if (d.canRetry) { inst.busy = false; return welcome(); }  // cancelled because files are in use: nothing changed
  if (d.cancelled) return S.close();
  if (!d.success) {
    if (!visible && !inst.oldGone) return S.close({ exitCode: 1 });
    await reveal();
    Object.assign(inst.steps.find((s) => s.id === 'copy'), { state: 'bad', why: d.error, fresh: true });
    inst.busy = false;
    return show(el('h1', { textContent: `${name} wasn’t installed` }),
      el('p', { textContent: inst.oldGone ? 'The old version is already removed. Your data is safe. Run this setup again.' : 'Everything setup changed has been put back.' }), drawSteps(),
      el('div', { className: 'actions' }, button('Close', () => S.close(), 'primary')));
  }
  await step('copy', 'ok');
  await step('menu', 'ok');
  let leftBehind = false;
  if (inst.after.length) {
    await step('after', 'now');
    let why = null;
    for (const o of inst.after) why = (await (takesOver(o) ? forgetOld() : removeOld(o))) || why;
    leftBehind = !!why;
    await step('after', why ? 'bad' : 'ok', why && `${why} You can uninstall it in Settings > Apps.`);
  }

  // The [Run] entry that opens the app. setup.finish() waits for its window and gives it the focus.
  const open = info.postInstall.find((x) => d.postInstall.includes(x.id));
  if (inst.auto && !leftBehind) return S.finish({ run: open ? [open.id] : [] });
  await reveal();
  inst.busy = false;
  show(el('h1', { textContent: `${name} is ready` }), drawSteps(),
    d.warnings.length > 0 && el('p', { className: 'note', textContent: d.warnings.join('\n') }),
    el('div', { className: 'actions' },
      open && button(`Open ${name}`, () => S.finish({ run: [open.id] }), 'primary'),
      button('Close', () => S.finish({ run: [] }))));
}

async function installer() {
  S.on('progress', (p) => { if (!bar) return; if (p.indeterminate) bar.removeAttribute('value'); else bar.value = p.percent / 100; });
  S.on('noreturn', () => { inst.noReturn = true; });
  S.on('done', installDone);
  S.on('closerequest', async () => {
    if ($('ask').open) return;
    if (!inst.busy) return S.close();
    if (inst.copying && !inst.noReturn && !inst.oldGone && await ask('Stop installing?', 'Setup puts everything back as it was.', 'Stop', 'Keep going') && inst.copying) S.cancel();
  });

  inst.old = await findOld();
  // Keep the desktop shortcut for someone who has one.
  const desktops = [(info.installed || inst.old.length) && '{desktop}', inst.old.some((o) => o.kind === 'msi') && '{commondesktop}'];
  for (const d of desktops.filter(Boolean))
    if ((await S.pathExists(`${d}\\${name}.lnk`)).exists) info.tasks.filter((t) => t.location === 'desktop').forEach((t) => inst.tasks.add(t.id));

  await planFolders();
  setScope(inst.scope);
  if (info.state) {  // started by switchScope() with administrator rights: go straight on
    if (!inst.old.some((o) => o.kind === 'nsis')) inst.old.push(...(info.state.old || []));
    inst.tasks = new Set(info.state.tasks || []);
    if (info.state.dir) inst.dir = info.state.dir;
    inst.auto = !!info.state.auto;
    if (info.unattended !== 'silent' || !inst.auto) await reveal();
    return startInstall();
  }
  // Suggest what the old copy had: the MSI was for everyone.
  if (info.canSwitchScope) setScope(inst.old.some((o) => o.kind === 'msi') ? 'global' : inst.old.length ? 'user' : info.preferredScope);
  if (!info.unattended) return welcome();

  // /S or /P, without or with a progress window
  if (info.update && !info.installed && !inst.old.length) return S.close({ exitCode: 3 });  // nothing to update
  inst.auto = true;
  if (info.unattended === 'passive') await reveal();
  startInstall();
}

// =============================================================================================
// Uninstall
// =============================================================================================
async function uninstaller() {
  // Tauri's folders for the app: its own data, and the WebView's (localStorage, cookies, cache).
  const data = [];
  for (const d of [`{appdata}\\${APP.identifier}`, `{localappdata}\\${APP.identifier}`])
    if ((await S.pathExists(d)).isDir) data.push(d);
  let busy = false;
  const remove = el('input', { type: 'checkbox' });
  const close = () => el('div', { className: 'actions' }, button('Close', () => S.close(), 'primary'));

  const confirm = () => show(
    el('h1', { textContent: `Uninstall ${name}?` }),
    el('p', { textContent: 'This removes the app and its shortcuts from this computer.' }),
    data.length > 0 && el('label', { className: 'check' }, remove, 'Also delete my data and settings'),
    el('div', { className: 'actions' }, button('Uninstall', start, 'primary danger'), button('Cancel', () => S.close())));

  async function start() {
    if (busy) return;
    busy = true;
    while (await appIsOpen())
      if (!(await ask(`${name} is open`, `Save your work and close ${name}, then continue.`, 'Continue'))) { busy = false; return; }
    show(el('h1', { textContent: `Removing ${name}` }), el('progress'));
    const r = await S.uninstall();
    if (!r.ok) done({ success: false, error: r.error });
  }
  async function done(d) {
    busy = false;
    if (d.cancelled) return confirm();
    if (!d.success) return show(el('h1', { textContent: 'Some parts couldn’t be removed' }), el('p', { className: 'note', textContent: d.error || (d.failed || []).join('\n') }), close());
    // Only now, so that a cancelled uninstall leaves the data alone.
    const kept = [];
    if (remove.checked) for (const dir of data) if (!(await S.deletePath(dir, { recursive: true })).ok) kept.push(dir);
    show(el('h1', { textContent: `${name} is uninstalled` }),
      el('p', { textContent: kept.length ? 'Some of your data couldn’t be deleted.' : remove.checked ? 'Your data was deleted too.' : data.length ? 'Your data is still here if you install it again.' : 'Nothing is left on this computer.' }), close());
  }
  S.on('done', done);
  S.on('closerequest', () => { if (!busy && !$('ask').open) S.close(); });
  confirm();
}

document.documentElement.style.setProperty('--accent', info.wizardColor);
document.title = info.mode === 'uninstall' ? `Uninstall ${name}` : `${name} Setup`;
(info.mode === 'uninstall' ? uninstaller : installer)();

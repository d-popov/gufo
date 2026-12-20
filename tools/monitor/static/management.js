'use strict';

(() => {
  const $ = (id) => document.getElementById(id);
  const endpoint = '/api/admin/management';
  const rowsByView = new Map(['loaded', 'profiles', 'jobs', 'catalog'].map((name) => [name, new Map()]));
  const cancellationRequests = new Set();
  const actionNames = { start: 'Start', stop: 'Stop', restart: 'Restart', install: 'Install', cancel: 'Cancel', save: 'Save', delete: 'Delete' };
  const number = new Intl.NumberFormat(undefined, { maximumFractionDigits: 1 });
  const pending = ({ state }) => state === 'queued' || state === 'running';
  const running = ({ state }) => ['active', 'reloading', 'refreshing'].includes(state);
  let access = false;
  let sessionVersion = 0;
  let snapshot;
  let fresh = false;
  let timer;
  let poll;
  let submitting = false;
  let lastAction;

  function text(element, value) {
    const next = String(value ?? '—');
    if (element.textContent !== next) element.textContent = next;
  }

  function size(bytes) {
    if (!(bytes > 0)) return '—';
    for (const unit of ['B', 'KiB', 'MiB', 'GiB', 'TiB']) {
      if (bytes < 1024 || unit === 'TiB') return `${number.format(bytes)} ${unit}`;
      bytes /= 1024;
    }
  }

  function cell(row, className = '') {
    const column = row.insertCell();
    if (className) column.className = className;
    return column;
  }

  function control(container, action, target, classes = 'secondary') {
    const button = document.createElement('button');
    button.className = classes;
    button.type = 'button';
    container.append(button);
    let confirmation;
    button.addEventListener('click', () => {
      if (button.getAttribute('aria-disabled') === 'true') return;
      if (confirmation && !window.confirm(confirmation)) return;
      void submit(action, String(target));
    });
    // aria-disabled plus the event guard keeps focus on a control when a job changes state.
    return (verb, name, enabled, message) => {
      confirmation = message;
      text(button, verb);
      const label = `${verb} ${name}`;
      const disabled = String(!enabled);
      if (button.getAttribute('aria-label') !== label) button.setAttribute('aria-label', label);
      if (button.getAttribute('aria-disabled') !== disabled) button.setAttribute('aria-disabled', disabled);
    };
  }

  function loadedRow(row) {
    const id = cell(row, 'wrap model-id');
    const context = cell(row, 'num');
    const sessions = cell(row, 'num');
    return (model) => {
      text(id, model.id);
      text(context, model.context_length == null ? '—' : number.format(model.context_length));
      text(sessions, model.sessions == null ? '—' : number.format(model.sessions));
    };
  }

  const basename = (path) => String(path ?? '').split('/').pop();

  function localButton(container, label, handler, classes = 'secondary') {
    const button = document.createElement('button');
    button.className = classes;
    button.type = 'button';
    text(button, label);
    button.addEventListener('click', handler);
    container.append(button);
    return button;
  }

  function profileSummary(profile) {
    if (profile.kind === 'speech') {
      return profile.services.map((service) => `${service.mode} ${basename(service.model)}`).join(', ');
    }
    const sessions = profile.session_classes.length
      ? profile.session_classes.map((row) => `${row.count} × ${number.format(row.context)}`).join(' + ')
      : profile.sessions ? `${profile.sessions} × ${number.format(profile.context ?? 0)}` : 'default sessions';
    const draft = profile.speculative === 'none' ? '' : `, ${profile.speculative}`;
    const companion = profile.companion ? ` + ${basename(profile.companion.model)} (port ${profile.companion.port})` : '';
    return `${basename(profile.model)}${draft}; ${sessions}${companion}`;
  }

  function profileRow(row, { id }) {
    const label = cell(row, 'wrap');
    const name = document.createElement('strong');
    const identifier = document.createElement('span');
    identifier.className = 'muted model-id';
    const details = document.createElement('details');
    details.className = 'job-details';
    const summary = document.createElement('summary');
    text(summary, 'Command');
    const command = document.createElement('pre');
    command.tabIndex = 0;
    details.append(summary, command);
    label.append(name, document.createElement('br'), identifier, details);
    const models = cell(row, 'wrap');
    const ports = cell(row);
    const state = cell(row);
    const actions = document.createElement('div');
    actions.className = 'profile-actions';
    cell(row).append(actions);
    const start = control(actions, 'start', id);
    const restart = control(actions, 'restart', id);
    const stop = control(actions, 'stop', id, 'secondary danger');
    let current;
    localButton(actions, 'Edit', () => openEditor(current));
    localButton(actions, 'Copy', () => openEditor({ ...current, id: '', label: `${current.label} copy` }, true));
    const remove = control(actions, 'delete', id, 'secondary danger');
    return (profile, { enabled, profiles }) => {
      current = profile;
      const title = profile.label || id;
      const overlap = (other) => other.id !== id && running(other) && other.ports.some((port) => profile.ports.includes(port));
      const other = profiles.find(overlap);
      text(name, title);
      text(identifier, `${profile.id} · ${profile.unit}${profile.disabled_reason ? ` · DISABLED: ${profile.disabled_reason}` : ''}`);
      text(command, `${profile.command}\n\nLog: ${profile.log}`);
      text(models, profileSummary(profile));
      text(ports, profile.ports.join(', '));
      text(state, profile.state);
      const stopped = ['inactive', 'failed'].includes(profile.state);
      start(other ? 'Switch to' : 'Start', title, enabled && stopped && !profile.disabled_reason,
        `${other ? `Switch from ${other.label || other.id} to ${title}` : `Start ${title}`}? ` +
        'Starting replaces any running profile on the same port and may interrupt in-flight requests.');
      restart('Restart', title, enabled && profile.state === 'active' && !profile.disabled_reason,
        `Restart ${title}? It stops and starts again with its saved settings, and in-flight requests are interrupted.`);
      // A container can outlive its unit (an older unit's stop that timed out): Stop removes it.
      stop('Stop', title, enabled && (!stopped || profile.container),
        `Stop ${title}? This will take the profile offline and may interrupt in-flight requests.`);
      remove('Delete', title, enabled && stopped, `Delete the profile ${title}? Its systemd unit is removed.`);
    };
  }

  // ---------------------------------------------------------------- profile editor
  const speechSlots = [];
  let editingId = null;

  function buildEditor() {
    for (let index = 0; index < 4; index++) {
      const row = document.createElement('div');
      row.className = 'speech-row';
      const mode = document.createElement('select');
      mode.setAttribute('aria-label', `Speech server ${index + 1} type`);
      for (const value of ['asr', 'tts']) mode.append(new Option(value, value));
      const port = document.createElement('input');
      port.type = 'number';
      port.min = '1024';
      port.max = '65535';
      port.placeholder = 'port';
      port.setAttribute('aria-label', `Speech server ${index + 1} port`);
      const model = document.createElement('input');
      model.setAttribute('list', 'model-dirs');
      model.placeholder = 'model directory (empty = unused)';
      model.setAttribute('aria-label', `Speech server ${index + 1} model directory`);
      row.append(mode, port, model);
      $('speech-rows').append(row);
      speechSlots.push({ mode, port, model });
    }
    // The companion form is the text-model form again, one more `gufo serve llm` in the same container.
    const toggle = document.createElement('label');
    toggle.id = 'companion-toggle';
    const check = document.createElement('input');
    check.type = 'checkbox';
    check.id = 'c-enabled';
    toggle.append(check, ' Also start a second model in this container (it loads after the first is listening)');
    const clone = $('llm-fields').cloneNode(true);
    clone.id = 'companion-fields';
    for (const element of clone.querySelectorAll('[id]')) element.id = element.id.replace(/^p-/, 'c-');
    clone.querySelector('legend').textContent = 'Companion model';
    const build = document.createElement('label');
    build.append('Gufo build ');
    const select = document.createElement('select');
    select.id = 'c-binary';
    build.append(select);
    clone.querySelector('legend').after(build);
    $('llm-fields').after(toggle, clone);
    buildClasses('p');
    buildClasses('c');
    check.addEventListener('change', syncKind);
    $('p-kind').addEventListener('change', syncKind);
    $('profile-new').addEventListener('click', () => openEditor(null));
    $('profile-cancel').addEventListener('click', closeEditor);
    $('profile-form').addEventListener('submit', saveProfile);
  }

  function syncKind() {
    const speech = $('p-kind').value === 'speech';
    $('llm-fields').hidden = speech;
    $('companion-toggle').hidden = speech;
    $('companion-fields').hidden = speech || !$('c-enabled').checked;
    $('speech-fields').hidden = !speech;
  }

  const setValue = (id, value) => { $(id).value = value ?? ''; };

  // Session classes: one row per class with its own alias, count and context. K and M mean 1024 and 1048576 tokens.
  const contextUnits = { k: 1024, m: 1024 * 1024 };

  function parseContext(value) {
    const match = /^(\d+(?:\.\d+)?)\s*([km])?$/i.exec(value.trim());
    return match ? Math.round(Number(match[1]) * (contextUnits[(match[2] ?? '').toLowerCase()] ?? 1)) : NaN;
  }

  function formatContext(tokens) {
    for (const [unit, size] of [['M', contextUnits.m], ['K', contextUnits.k]]) {
      if (tokens % size === 0) return `${tokens / size}${unit}`;
    }
    return String(tokens);
  }

  const classRows = (prefix) => [...$(`${prefix}-classes`).querySelectorAll('.class-row')];

  function updateClassTotal(prefix) {
    let sessions = 0;
    let tokens = 0;
    for (const row of classRows(prefix)) {
      const [, count, context] = row.querySelectorAll('input');
      const n = Number(count.value);
      const c = parseContext(context.value);
      if (Number.isInteger(n) && n > 0) sessions += n;
      if (Number.isInteger(n) && n > 0 && c > 0) tokens += n * c;
    }
    text($(`${prefix}-classes`).querySelector('.class-total'),
      `${number.format(sessions)} sessions, ${number.format(tokens)} context tokens in total (${number.format(tokens / contextUnits.m)}M)`);
  }

  function addClassRow(prefix, { name = '', count = '', context = '' } = {}) {
    const row = document.createElement('div');
    row.className = 'class-row';
    const fields = [
      ['text', 'Model alias', 'model alias (empty = default)', name],
      ['number', 'Sessions', 'sessions', count],
      ['text', 'Context in tokens', 'context: 128K, 1M or 131072', context === '' ? '' : formatContext(context)],
    ].map(([type, label, placeholder, value]) => {
      const input = document.createElement('input');
      input.type = type;
      input.placeholder = placeholder;
      input.value = value;
      input.setAttribute('aria-label', label);
      if (type === 'number') input.min = '1';
      else input.spellcheck = false;
      input.addEventListener('input', () => updateClassTotal(prefix));
      return input;
    });
    row.append(...fields);
    localButton(row, '−', () => { row.remove(); updateClassTotal(prefix); }).setAttribute('aria-label', 'Remove this session class');
    $(`${prefix}-classes`).querySelector('.class-rows').append(row);
    updateClassTotal(prefix);
  }

  function buildClasses(prefix) {
    const box = $(`${prefix}-classes`);
    const title = document.createElement('strong');
    title.textContent = 'Sessions';
    const hint = document.createElement('span');
    hint.className = 'muted';
    hint.textContent = ' Each row is a pool of concurrent requests with its own context, named by the model alias it serves. A single row without an alias is the plain default.';
    const rows = document.createElement('div');
    rows.className = 'class-rows';
    const total = document.createElement('p');
    total.className = 'muted class-total';
    box.append(title, hint, rows);
    localButton(box, '+ Add class', () => addClassRow(prefix));
    box.append(total);
  }

  function writeClasses(prefix, source) {
    $(`${prefix}-classes`).querySelector('.class-rows').replaceChildren();
    if (source.session_classes?.length) {
      for (const row of source.session_classes) addClassRow(prefix, row);
    } else {
      addClassRow(prefix, { count: source.sessions ?? '', context: source.context ?? '' });
    }
  }

  function readClasses(prefix) {
    const rows = classRows(prefix).map((row) => {
      const [name, count, context] = [...row.querySelectorAll('input')].map((input) => input.value.trim());
      return { name, count, context };
    }).filter((row) => row.name || row.count || row.context);
    const toCount = (value, index) => {
      const parsed = Number(value);
      if (!Number.isInteger(parsed) || parsed < 1) throw new Error(`Session row ${index + 1}: sessions must be a whole number, at least 1`);
      return parsed;
    };
    const toContext = (value, index) => {
      const parsed = parseContext(value);
      if (!(parsed >= 256)) throw new Error(`Session row ${index + 1}: context must be at least 256 tokens, like 128K, 1M or 131072`);
      return parsed;
    };
    if (rows.length === 1 && !rows[0].name) {  // the plain default: either value may stay empty
      return { classes: [], sessions: rows[0].count ? toCount(rows[0].count, 0) : null,
        context: rows[0].context ? toContext(rows[0].context, 0) : null };
    }
    const classes = rows.map((row, index) => {
      if (!row.name) throw new Error(`Session row ${index + 1} needs a model alias when there are several rows`);
      return { name: row.name, count: toCount(row.count, index), context: toContext(row.context, index) };
    });
    return { classes, sessions: null, context: null };
  }

  function writeServer(prefix, source) {
    const field = (name) => `${prefix}-${name}`;
    setValue(field('model'), source.model);
    setValue(field('mmproj'), source.mmproj);
    setValue(field('speculative'), source.speculative ?? 'none');
    setValue(field('draft'), source.draft_model);
    setValue(field('port'), source.port);
    writeClasses(prefix, source);
    setValue(field('cache'), source.cache_ram_bytes);
    setValue(field('pending'), source.max_pending);
    setValue(field('peek'), source.peek_sessions);
    setValue(field('extra'), (source.extra_args ?? []).join(' '));
  }

  function openEditor(profile, copy = false) {
    const form = $('profile-form');
    editingId = profile && !copy ? profile.id : null;
    text($('profile-form-title'), editingId ? `Edit ${profile.label}` : copy ? 'Copy profile' : 'New profile');
    text($('profile-error'), '');
    text($('profile-note'), editingId ? 'The ID is fixed. Changes apply when the profile is next started.' : '');
    $('p-id').readOnly = Boolean(editingId);
    const source = profile ?? { kind: 'llm', port: 1234, speculative: 'none', session_classes: [], services: [], peek_sessions: 32 };
    setValue('p-id', source.id);
    setValue('p-label', source.label);
    setValue('p-kind', source.kind);
    setValue('p-binary', source.binary ?? $('p-binary').options[0]?.value);
    setValue('p-memory', source.memory_max_gib);
    setValue('p-disabled', source.disabled_reason);
    writeServer('p', source);
    $('c-enabled').checked = Boolean(source.companion);
    setValue('c-binary', source.companion?.binary ?? $('c-binary').options[0]?.value);
    writeServer('c', source.companion ?? { port: 1238, speculative: 'none', session_classes: [] });
    speechSlots.forEach((slot, index) => {
      const service = source.services?.[index];
      slot.mode.value = service?.mode ?? 'asr';
      slot.port.value = service?.port ?? '';
      slot.model.value = service?.model ?? '';
    });
    syncKind();
    form.hidden = false;
    $('p-label').focus();
  }

  function closeEditor() {
    $('profile-form').hidden = true;
    editingId = null;
  }

  const optionalNumber = (id) => {
    const value = $(id).value.trim();
    return value === '' ? null : Number(value);
  };


  // The fields of one `gufo serve llm` process: the profile's own (prefix p) or its companion's (prefix c).
  function readServer(prefix) {
    const field = (name) => `${prefix}-${name}`;
    const cache = $(field('cache')).value.trim();
    const cacheNumber = Number(cache);
    const { classes, sessions, context } = readClasses(prefix);
    return {
      model: $(field('model')).value.trim(),
      mmproj: $(field('mmproj')).value.trim() || null,
      speculative: $(field('speculative')).value,
      draft_model: $(field('draft')).value.trim() || null,
      port: Number($(field('port')).value),
      session_classes: classes,
      sessions,
      context,
      cache_ram_bytes: cache === '' ? null : cache === 'off' || Number.isNaN(cacheNumber) ? cache : cacheNumber,
      max_pending: optionalNumber(field('pending')) ?? 16,
      // One number: a single client may use the whole queue, so the queue length is the only limit.
      max_pending_per_client: optionalNumber(field('pending')) ?? 16,
      peek_sessions: optionalNumber(field('peek')),
      extra_args: $(field('extra')).value.trim().split(/\s+/).filter(Boolean),
    };
  }

  function readProfile() {
    const kind = $('p-kind').value;
    const profile = { id: $('p-id').value.trim(), label: $('p-label').value.trim(), kind, binary: $('p-binary').value,
      memory_max_gib: optionalNumber('p-memory'), disabled_reason: $('p-disabled').value.trim() || null };
    if (kind === 'speech') {
      profile.services = speechSlots.filter((slot) => slot.model.value.trim()).map((slot) => (
        { mode: slot.mode.value, port: Number(slot.port.value), model: slot.model.value.trim() }));
      return profile;
    }
    Object.assign(profile, readServer('p'));
    profile.companion = $('c-enabled').checked ? { binary: $('c-binary').value, ...readServer('c') } : null;
    return profile;
  }

  async function saveProfile(event) {
    event.preventDefault();
    let profile;
    try {
      profile = readProfile();
    } catch (error) {
      text($('profile-error'), error.message);
      return;
    }
    if (!editingId && snapshot?.profiles.some((existing) => existing.id === profile.id)) {
      text($('profile-error'), `A profile with the ID ${profile.id} exists; edit it instead.`);
      return;
    }
    if (await submit('save', profile.id, { action: 'save', profile })) closeEditor();
  }

  // Datalists and the build menu follow the server's findings without disturbing what is typed.
  function fillOptions(list, values) {
    const key = values.join('\n');
    if (list.dataset.key === key) return;
    list.dataset.key = key;
    const selected = list.value;
    list.replaceChildren(...values.map((value) => new Option(value, value)));
    if (list.tagName === 'SELECT' && values.includes(selected)) list.value = selected;
  }

  function catalogRow(row, { id }) {
    text(cell(row, 'wrap model-id'), id);
    const description = cell(row, 'wrap');
    const status = cell(row);
    const extension = cell(row);
    const defaultSize = cell(row, 'num');
    const install = control(cell(row), 'install', id);
    return (model, { enabled, downloads }) => {
      const offered = model.downloadable && ['available', 'update available'].includes(model.status);
      text(description, model.description || '—');
      text(status, model.status);
      text(extension, model.extensionStatus);
      text(defaultSize, size(model.defaultBytes));
      install(model.status === 'update available' ? 'Update' : 'Install', id,
        enabled && offered && !downloads.has(id));
    };
  }

  function jobRow(row, { action, target, id }) {
    const title = `${actionNames[action] ?? action} #${id}`;
    text(cell(row), title);
    text(cell(row, 'wrap'), target);
    const state = cell(row);
    const details = document.createElement('details');
    details.className = 'job-details';
    const summary = document.createElement('summary');
    text(summary, 'View log');
    summary.setAttribute('aria-label', `View log for ${title}`);
    const log = document.createElement('pre');
    log.tabIndex = 0;
    log.setAttribute('aria-label', `Log for ${title}`);
    details.append(summary, log);
    cell(row).append(details);
    const actions = cell(row);
    const cancel = action === 'install' && control(actions, 'cancel', id);
    return (job, enabled) => {
      const cancelling = pending(job) && cancellationRequests.has(String(id));
      text(state, cancelling ? 'cancelling' : job.state);
      state.className = job.state === 'failed' ? 'bad' : '';
      text(log, job.output || 'No output yet.');
      if (cancel) cancel('Cancel', `install job #${id} for ${target}`, enabled && pending(job) && !cancelling);
    };
  }

  // Keep the nodes for existing records, including open logs and focused controls.
  function updateRows(name, items, makeRow, options, showEmpty = true) {
    const body = $(`${name}-rows`);
    const table = $(`${name}-table`);
    const rows = rowsByView.get(name);
    const current = new Set();
    let nextRow = null;
    for (let i = items.length - 1; i >= 0; i--) {
      const item = items[i];
      current.add(item.id);
      if (!rows.has(item.id)) {
        const row = document.createElement('tr');
        rows.set(item.id, { row, update: makeRow(row, item) });
        body.insertBefore(row, nextRow);
      }
      const { row, update } = rows.get(item.id);
      update(item, options);
      nextRow = row;
    }
    for (const [id, { row }] of rows) {
      if (current.has(id)) continue;
      if (row.contains(document.activeElement)) {
        for (const button of row.querySelectorAll('button')) button.setAttribute('aria-disabled', 'true');
      } else {
        row.remove();
        rows.delete(id);
      }
    }
    table.hidden = rows.size === 0 && table !== document.activeElement;
    $(`${name}-empty`).hidden = rows.size !== 0 || !showEmpty;
  }

  function render() {
    if (!snapshot) return;
    const { profiles, jobs, models, active_models: loaded, server_state: serverState, catalog_error: catalogError } = snapshot;
    const enabled = fresh && !submitting;
    const downloads = new Set(jobs.filter((job) => job.action === 'install' && pending(job)).map((job) => job.target));
    const serviceJob = jobs.some((job) => pending(job) && (job.action === 'start' || job.action === 'stop'));
    const active = jobs.filter(pending);
    for (const id of cancellationRequests) {
      if (!active.some((job) => String(job.id) === id)) cancellationRequests.delete(id);
    }
    text($('server-state'), serverState || 'unknown');
    text($('catalog-error'), catalogError ? `Catalog unavailable: ${catalogError}` : '');
    updateRows('loaded', loaded, loadedRow);
    updateRows('profiles', profiles, profileRow, { enabled: enabled && !serviceJob, profiles });
    fillOptions($('model-files'), (snapshot.files ?? []).map((file) => file.path));
    fillOptions($('model-dirs'), snapshot.directories ?? []);
    fillOptions($('p-binary'), snapshot.binaries ?? []);
    // A companion may also be a llama.cpp server, for a model Gufo cannot load yet.
    fillOptions($('c-binary'), [...(snapshot.binaries ?? []), ...(snapshot.llama_binaries ?? [])]);
    updateRows('jobs', jobs, jobRow, enabled);
    updateRows('catalog', models, catalogRow, { enabled: enabled && !catalogError, downloads }, !catalogError);
    if (lastAction) {
      const { action, id } = lastAction;
      const job = jobs.find((entry) => String(entry.id) === id);
      const result = action === 'cancel' ? `Cancellation requested for job #${id}` : `${actionNames[action]} job #${id} accepted`;
      text($('action-status'), `${result}${job ? ` (${job.state})` : ''}.`);
    }
  }

  function notice(message, signIn = false) {
    const element = $('management-notice');
    element.hidden = !message;
    text(element, message);
    $('management-signin').hidden = !signIn;
  }

  function revokeAccess(signIn) {
    closeEditor();
    clearTimeout(timer);
    if (access) sessionVersion++;
    access = fresh = false;
    snapshot = lastAction = undefined;
    cancellationRequests.clear();
    $('management-content').hidden = true;
    for (const [name, rows] of rowsByView) {
      if (rows.size) $(`${name}-rows`).replaceChildren();
      rows.clear();
    }
    text($('action-status'), '');
    text($('action-error'), '');
    notice(signIn ? 'Sign in as the admin to manage models.' : 'Model management is only available on the configured local monitor.', signIn);
  }

  async function request(method, body) {
    const response = await fetch(endpoint, {
      method, credentials: 'same-origin', cache: 'no-store',
      ...(body && { headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) }),
    });
    if (response.ok) return response.json();
    const error = await response.json().catch(() => null);
    throw Object.assign(new Error(error?.error || `HTTP ${response.status}`), { status: response.status });
  }

  function schedule() {
    clearTimeout(timer);
    if (access && !submitting) timer = setTimeout(refresh, 2000);
  }

  async function load(version) {
    try {
      const data = await request('GET');
      if (version !== sessionVersion) return;
      snapshot = data;
      fresh = true;
      render();
      $('management-content').hidden = false;
      notice('');
    } catch (error) {
      if (version !== sessionVersion) return;
      if (error.status === 401 || error.status === 404) {
        revokeAccess(error.status === 401);
      } else {
        fresh = false;
        render();
        notice(`Could not refresh model management: ${error.message}. Retrying…`);
      }
    }
  }

  function refresh() {
    clearTimeout(timer);
    if (!access || poll) return poll;
    poll = load(sessionVersion).finally(() => {
      poll = undefined;
      schedule();
    });
    return poll;
  }

  async function submit(action, target, body = { action, target }) {
    if (!fresh || submitting) return;
    const version = sessionVersion;
    const errorBox = action === 'save' ? $('profile-error') : $('action-error');
    submitting = true;
    clearTimeout(timer);
    lastAction = undefined;
    text($('action-error'), '');
    text($('profile-error'), '');
    text($('action-status'), 'Sending request…');
    render();
    try {
      // Let a poll already in progress finish before posting or refreshing after the action.
      await poll;
      if (version !== sessionVersion) return;
      if (!fresh) throw new Error('The current state could not be refreshed');
      const result = await request('POST', body);
      if (version !== sessionVersion) return;
      if (result.id === undefined) {  // saved or deleted at once, no job
        text($('action-status'), action === 'save'
          ? `Saved ${result.profile.label}.${result.restart_required ? ' Restart it to apply the changes.' : ''}`
          : `Deleted ${target}.`);
        return result;
      }
      if (action === 'cancel') cancellationRequests.add(target);
      lastAction = { action, id: String(result.id) };
      render();
      return result;
    } catch (error) {
      if (version !== sessionVersion) return;
      if (error.status === 401) revokeAccess(true);
      else {
        text($('action-status'), '');
        text(errorBox, `${actionNames[action]} failed: ${error.message}`);
      }
    } finally {
      if (access) await refresh();
      submitting = false;
      render();
      schedule();
    }
  }

  buildEditor();
  window.GufoHeader.init({ onSession(session) {
    if (!session.admin || session.management !== true) {
      revokeAccess(!session.admin);
    } else if (!access) {
      access = true;
      notice('Loading model management…');
      if (!submitting) void refresh();
    }
  } });
  window.GufoHeader.refresh().catch((error) => notice(`Could not check admin access: ${error.message}`));
})();

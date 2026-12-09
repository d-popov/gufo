'use strict';

(() => {
  const $ = (id) => document.getElementById(id);
  const endpoint = '/api/admin/management';
  const rowsByView = new Map(['loaded', 'profiles', 'jobs', 'catalog'].map((name) => [name, new Map()]));
  const cancellationRequests = new Set();
  const actionNames = { start: 'Start', stop: 'Stop', install: 'Install', cancel: 'Cancel' };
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

  function profileRow(row, { id }) {
    const label = cell(row, 'wrap');
    const state = cell(row);
    const actions = document.createElement('div');
    actions.className = 'profile-actions';
    cell(row).append(actions);
    const start = control(actions, 'start', id);
    const stop = control(actions, 'stop', id, 'secondary danger');
    return (profile, { enabled, activeProfile }) => {
      const name = profile.label || id;
      const other = activeProfile && activeProfile.id !== id && (activeProfile.label || activeProfile.id);
      text(label, name);
      text(state, profile.state);
      start(other ? 'Switch to' : 'Start', name, enabled && ['inactive', 'failed'].includes(profile.state),
        `${other ? `Switch from ${other} to ${name}` : `Start ${name}`}? ` +
        'Starting replaces any other running managed profile and may interrupt in-flight requests.');
      stop('Stop', name, enabled && running(profile),
        `Stop ${name}? This will take the profile offline and may interrupt in-flight requests.`);
    };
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
    updateRows('profiles', profiles, profileRow, { enabled: enabled && !serviceJob, activeProfile: profiles.find(running) });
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

  async function submit(action, target) {
    if (!fresh || submitting) return;
    const version = sessionVersion;
    submitting = true;
    clearTimeout(timer);
    lastAction = undefined;
    text($('action-error'), '');
    text($('action-status'), 'Sending request…');
    render();
    try {
      // Let a poll already in progress finish before posting or refreshing after the action.
      await poll;
      if (version !== sessionVersion) return;
      if (!fresh) throw new Error('The current state could not be refreshed');
      const { id } = await request('POST', { action, target });
      if (version !== sessionVersion) return;
      if (action === 'cancel') cancellationRequests.add(target);
      lastAction = { action, id: String(id) };
      render();
    } catch (error) {
      if (version !== sessionVersion) return;
      if (error.status === 401) revokeAccess(true);
      else {
        text($('action-status'), '');
        text($('action-error'), `${actionNames[action]} failed: ${error.message}`);
      }
    } finally {
      if (access) await refresh();
      submitting = false;
      render();
      schedule();
    }
  }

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

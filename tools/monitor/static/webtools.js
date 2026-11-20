'use strict';

// The chat's browser tools. The model's tool calls run here, in the user's own browser:
// the inference server never fetches anything. A page can only read a response when the
// site allows it (CORS), so fetch_url asks the site directly first, without cookies. A
// site that does not allow it is read through the public reader at READER instead, which
// then sees that URL; every such step is labelled. web_search reads a search engine's result
// page the same way, because no search engine allows browser reads: the engines of SEARCH are
// tried in order until one returns results. Set READER to '' to use only sites that allow
// it (and no search).

window.GufoWebTools = (() => {
  const READER = 'https://r.jina.ai/';
  // Result pages the reader can fetch. The reader blocks an engine for everyone for a while when
  // it sees abuse, and engines turn it away with a challenge page; either way the next one
  // answers. `own` lists the sites whose links are the engine's, not results.
  const SEARCH = [
    { name: 'DuckDuckGo', url: 'https://html.duckduckgo.com/html/?q=', own: ['duckduckgo.com', 'duck.co', 'spreadprivacy.com'] },
    { name: 'Brave', url: 'https://search.brave.com/search?q=', own: ['brave.com'] },
    { name: 'Bing', url: 'https://www.bing.com/search?q=', own: ['bing.com', 'microsoft.com', 'live.com', 'msn.com', 'office.com'] },
    { name: 'DuckDuckGo Lite', url: 'https://lite.duckduckgo.com/lite/?q=', own: ['duckduckgo.com', 'duck.co', 'spreadprivacy.com'] },
  ];
  const SEARCH_REST_MS = 5 * 60 * 1000;  // an engine the reader refused is not asked again this long
  const MAX_BYTES = 2 * 1024 * 1024;
  const TIMEOUT_MS = 20000;
  const DEFAULT_CHARS = 8000;
  const SEARCH_CHARS = 6000;
  const MAX_CHARS = 30000;
  // Pictures and video come from Wikimedia Commons: freely licensed, readable from a browser
  // (CORS), and served from two hosts only, which is all the chat page's CSP lets an <img> or
  // <video> load. The model never supplies a media address; it only names what to look for.
  const COMMONS = 'https://commons.wikimedia.org/w/api.php';
  const MEDIA_HOSTS = ['upload.wikimedia.org', 'thumb.wikimedia.org'];
  const MEDIA_MAX = 8;

  const TOOLS = [
    {
      type: 'function',
      function: {
        name: 'web_search',
        description: 'Search the web. Returns result titles, URLs and snippets; read a result with fetch_url.',
        parameters: {
          type: 'object',
          properties: { query: { type: 'string', description: 'The search query.' } },
          required: ['query'],
        },
      },
    },
    {
      type: 'function',
      function: {
        name: 'fetch_url',
        description: 'Fetch a public http(s) page or API URL and return its text. Use it to read pages found by web_search or public JSON APIs.',
        parameters: {
          type: 'object',
          properties: {
            url: { type: 'string', description: 'The full URL.' },
            max_chars: { type: 'integer', description: `Text to return, default ${DEFAULT_CHARS}, at most ${MAX_CHARS}.` },
          },
          required: ['url'],
        },
      },
    },
    {
      type: 'function',
      function: {
        name: 'find_media',
        description: 'Find freely licensed photos or short videos on Wikimedia Commons and show them to the user in the chat. '
          + 'You get their titles, licenses and page URLs but cannot see them. Use it when the user asks to see pictures or videos.',
        parameters: {
          type: 'object',
          properties: {
            query: { type: 'string', description: 'What to look for, in a few words.' },
            kind: { type: 'string', enum: ['image', 'video'], description: 'image (default) or video.' },
            count: { type: 'integer', description: `How many, default 6, at most ${MEDIA_MAX}.` },
          },
          required: ['query'],
        },
      },
    },
  ];

  class ToolError extends Error {}

  // Names a browser must not be aimed at: this machine, its network, IP addresses.
  function privateName(host) {
    const name = host.toLowerCase().replace(/^\[|\]$/g, '');
    return name === 'localhost' || /\.(localhost|local|internal|lan|home|corp)$/.test(name)
      || !name.includes('.') || /^[\d.]+$/.test(name) || name.includes(':');
  }

  function parseTarget(value) {
    let target;
    try { target = new URL(String(value ?? '').trim()); } catch { throw new ToolError('not a valid URL'); }
    if (target.protocol !== 'http:' && target.protocol !== 'https:') throw new ToolError('only http and https URLs');
    if (target.username || target.password) throw new ToolError('URLs with credentials are not fetched');
    if (privateName(target.hostname)) throw new ToolError('local and IP-address URLs are not fetched');
    return target;
  }

  // Runs work(signal) with the caller's abort and a time limit. A caller abort rethrows.
  async function withTimeout(signal, work) {
    const inner = new AbortController();
    const abort = () => inner.abort();
    if (signal?.aborted) abort(); else signal?.addEventListener('abort', abort, { once: true });
    const timer = setTimeout(abort, TIMEOUT_MS);
    try {
      return await work(inner.signal);
    } catch (error) {
      if (signal?.aborted) throw error;
      if (inner.signal.aborted) throw new ToolError('timed out');
      throw error;
    } finally {
      clearTimeout(timer);
      signal?.removeEventListener('abort', abort);
    }
  }

  function get(url, signal, accept) {
    return fetch(url, {
      credentials: 'omit', referrerPolicy: 'no-referrer', cache: 'no-store', redirect: 'follow',
      headers: { Accept: accept }, signal,
    });
  }

  // The body as text, at most MAX_BYTES.
  async function readBody(response) {
    const reader = response.body?.getReader?.();
    if (!reader) return (await response.text()).slice(0, MAX_BYTES);
    const chunks = [];
    let total = 0;
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      chunks.push(value);
      total += value.length;
      if (total > MAX_BYTES) { reader.cancel().catch(() => {}); break; }
    }
    const bytes = new Uint8Array(Math.min(total, MAX_BYTES + 1));
    let offset = 0;
    for (const chunk of chunks) {
      const room = bytes.length - offset;
      if (room <= 0) break;
      bytes.set(chunk.subarray(0, room), offset);
      offset += Math.min(chunk.length, room);
    }
    return new TextDecoder().decode(bytes);
  }

  function readable(type) {
    return /^(text\/|application\/(json|[\w.+-]*\+json|xml|[\w.+-]*\+xml|javascript))/i.test(type)
      || type === '';
  }

  function htmlToText(html, base) {
    const doc = new DOMParser().parseFromString(html, 'text/html');
    doc.querySelectorAll('script,style,noscript,template,svg,iframe').forEach((node) => node.remove());
    for (const link of doc.querySelectorAll('a[href]')) {
      try {
        const href = new URL(link.getAttribute('href'), base);
        if (/^https?:$/.test(href.protocol)) link.textContent = `${link.textContent.trim()} (${href.href})`;
      } catch { /* a link that does not parse stays as text */ }
    }
    const title = doc.title.trim();
    const text = (doc.body?.textContent ?? '').replace(/[ \t\r\f\v]+/g, ' ').replace(/\s*\n\s*/g, '\n')
      .replace(/\n{3,}/g, '\n\n').trim();
    return title ? `${title}\n\n${text}` : text;
  }

  function clip(text, maxChars) {
    if (text.length <= maxChars) return text;
    return `${text.slice(0, maxChars)}\n[truncated: first ${maxChars.toLocaleString()} of ${text.length.toLocaleString()} characters]`;
  }

  // The answer from the site itself, or null when the browser may not read it.
  async function direct(target, signal) {
    if (target.protocol !== 'https:') return null;  // an https page cannot read http
    return withTimeout(signal, async (inner) => {
      let response;
      try {
        response = await get(target.href, inner, 'application/json, text/plain;q=0.9, text/html;q=0.8, */*;q=0.1');
      } catch (error) {
        if (inner.aborted) throw error;
        return null;  // not allowed by the site (CORS), or no network
      }
      const type = (response.headers.get('content-type') || '').split(';')[0].trim().toLowerCase();
      if (!readable(type)) throw new ToolError(`not text (${type})`);
      let body = await readBody(response);
      if (/html/.test(type)) body = htmlToText(body, response.url || target.href);
      const status = response.ok ? '' : `HTTP ${response.status} ${response.statusText || ''}`.trim() + '\n';
      return { text: status + body, via: 'direct' };
    });
  }

  async function reader(target, signal) {
    if (!READER) throw new ToolError('this site does not allow reading it from a browser, and the reader is off');
    return withTimeout(signal, async (inner) => {
      let response;
      try {
        response = await get(READER + target.href, inner, 'text/plain, */*;q=0.1');
      } catch (error) {
        if (inner.aborted) throw error;
        throw Object.assign(new ToolError('could not reach the reader (r.jina.ai)'), { readerDown: true });
      }
      if (response.status === 429) {
        throw Object.assign(new ToolError('the reader (r.jina.ai) rate limit is reached; try again in a minute'),
          { readerDown: true });
      }
      if (!response.ok) throw new ToolError(`the reader (r.jina.ai) failed (HTTP ${response.status})`);
      return { text: await readBody(response), via: 'reader' };
    });
  }

  // Engines wrap result links in a redirect (DuckDuckGo: uddg=, Bing: u=a1 and base64); the
  // model needs the real addresses. Images are dropped: their data addresses fill the page.
  function unwrapBing(match, encoded) {
    try {
      const padded = encoded.replace(/-/g, '+').replace(/_/g, '/');
      const target = atob(padded + '='.repeat((4 - (padded.length % 4)) % 4));
      return /^https?:\/\/[\x21-\x7e]+$/.test(target) ? target : match;
    } catch { return match; }
  }

  function unwrapSearchLinks(text) {
    return text
      .replace(/!\[[^\]]*\]\([^)]*\)/g, '')
      .replace(/\[\]\([^)]*\)/g, '')
      .replace(/https?:\/\/duckduckgo\.com\/l\/\?uddg=([^&)\s]+)[^)\s]*/g, (match, encoded) => {
        try { return decodeURIComponent(encoded); } catch { return match; }
      })
      .replace(/https?:\/\/www\.bing\.com\/ck\/a\?[^)\s]*?[?&]u=a1([\w-]+)[^)\s]*/g, unwrapBing);
  }

  // The links of a result page that lead to a result: titled links to a site that is not the
  // engine's or its owner's, and not the privacy, terms and help links of a page's footer.
  const FOOTER = /^\W*(privacy|terms|legal|cookies?|help|feedback|about|contact|advertis|sign in|settings|skip|accessibility)/i;
  const CHALLENGE = /verif(y|ying)\b.{0,20}\b(you|your|request|browser)|captcha|unusual traffic|not a robot|checking your browser|AbuseAlleviation|access denied|just a moment|enable javascript/i;

  function resultLinks(text, own) {
    const links = [];
    for (const [, title, address] of text.matchAll(/\[([^\]]{3,})\]\((https?:\/\/[^)\s]+)[^)]*\)/g)) {
      let host;
      try { host = new URL(address).hostname; } catch { continue; }
      if (own.some((domain) => host === domain || host.endsWith(`.${domain}`)) || FOOTER.test(title)) continue;
      links.push(address);
    }
    return links;
  }

  // Whether the page is results: a challenge or error page says so, and has at most a few
  // footer links that are not results; a real page has several links, whatever its snippets say.
  function hasResults(text, own) {
    const links = resultLinks(text, own);
    return links.length > 0 && (links.length >= 3 || !CHALLENGE.test(text));
  }

  function clamp(value) {
    const number = Math.floor(Number(value));
    return Number.isFinite(number) && number > 0 ? Math.min(number, MAX_CHARS) : DEFAULT_CHARS;
  }

  async function fetchUrl(args, signal) {
    const target = parseTarget(args?.url);
    const maxChars = clamp(args?.max_chars);
    const found = (await direct(target, signal)) ?? (await reader(target, signal));
    return { text: clip(found.text, maxChars), via: found.via };
  }

  const resting = new Map();  // engine name -> when the reader may be asked for it again

  async function webSearch(args, signal) {
    const query = String(args?.query ?? '').trim();
    if (!query) throw new ToolError('the query is empty');
    // An engine the reader just refused goes last: it is still tried when nothing else answers.
    const now = Date.now();
    const asleep = (engine) => (resting.get(engine.name) ?? 0) > now;
    const order = [...SEARCH.filter((engine) => !asleep(engine)), ...SEARCH.filter(asleep)];
    const failures = [];
    for (const engine of order) {
      let found;
      try {
        found = await reader(new URL(engine.url + encodeURIComponent(query)), signal);
      } catch (error) {
        if (signal?.aborted || !(error instanceof ToolError)) throw error;
        // The reader unreachable or out of requests would fail the next engine too.
        if (error.readerDown) throw error;
        resting.set(engine.name, Date.now() + SEARCH_REST_MS);
        failures.push(`${engine.name}: ${error.message}`);
        continue;
      }
      const text = unwrapSearchLinks(found.text);
      if (hasResults(text, engine.own)) return { text: clip(text, SEARCH_CHARS), via: found.via };
      failures.push(`${engine.name}: no results`);
    }
    throw new ToolError(`no search engine answered (${failures.join('; ')})`);
  }

  function https(value, hosts) {
    try {
      const url = new URL(String(value));
      return url.protocol === 'https:' && !url.username && !url.password && hosts.includes(url.hostname) ? url : null;
    } catch { return null; }
  }

  const plain = (value, max) => String(value ?? '').replace(/<[^>]*>/g, '').replace(/\s+/g, ' ').trim().slice(0, max);

  // One media item as the chat may show it, or null. Used when a tool finds it and again when a
  // saved chat is drawn, so only addresses on the media hosts ever reach an <img> or <video>.
  function safeMedia(item) {
    const kind = item?.kind === 'video' ? 'video' : item?.kind === 'image' ? 'image' : null;
    const thumb = https(item?.thumb, MEDIA_HOSTS);
    const page = https(item?.page, ['commons.wikimedia.org']);
    if (!kind || !thumb || !page) return null;
    let src = thumb;
    if (kind === 'video') {
      src = https(item.src, ['upload.wikimedia.org']);
      if (!src) return null;
    }
    return {
      kind, title: plain(item.title, 120), src: src.href, thumb: thumb.href, page: page.href,
      license: plain(item.license, 60), author: plain(item.author, 80),
    };
  }

  const NAME = /^File:/i;
  const EXTENSION = /\.[a-z0-9]{2,5}$/i;

  async function findMedia(args, signal) {
    const query = String(args?.query ?? '').trim();
    if (!query) throw new ToolError('the query is empty');
    const kind = args?.kind === 'video' ? 'video' : 'image';
    const wanted = Number(args?.count);
    const count = Number.isFinite(wanted) && wanted >= 1 ? Math.min(Math.floor(wanted), MEDIA_MAX) : 6;
    const url = `${COMMONS}?${new URLSearchParams({
      action: 'query', format: 'json', origin: '*', generator: 'search', gsrnamespace: '6',
      gsrsearch: `${query} filetype:${kind === 'video' ? 'video' : 'bitmap'}`, gsrlimit: String(count * 2),
      prop: kind === 'video' ? 'imageinfo|videoinfo' : 'imageinfo', iiprop: 'url|mime|extmetadata', iiurlwidth: '480',
      viprop: 'derivatives',
      iiextmetadatafilter: 'LicenseShortName|Artist',
    })}`;
    const body = await withTimeout(signal, async (inner) => {
      const response = await get(url, inner, 'application/json');
      if (!response.ok) throw new ToolError(`Wikimedia Commons answered HTTP ${response.status}`);
      try { return JSON.parse(await readBody(response)); } catch { throw new ToolError('Wikimedia Commons sent no usable answer'); }
    });
    const pages = Object.values(body?.query?.pages ?? {}).sort((a, b) => (a.index ?? 0) - (b.index ?? 0));
    const media = [];
    for (const page of pages) {
      const info = page?.imageinfo?.[0];
      const mime = String(info?.mime ?? '');
      // Video must be something a browser plays; a vector or a scan is not a photo.
      if (kind === 'video' ? !/^video\/(webm|mp4)$/.test(mime) : !/^image\/(jpeg|png|webp)$/.test(mime)) continue;
      let original = https(info?.url, ['upload.wikimedia.org']);
      if (kind === 'video') {
        // The original can be a hundred megabytes. Commons keeps smaller VP9 renditions; play the
        // one nearest 480p, and the original only when there is none.
        const rendition = (page.videoinfo?.[0]?.derivatives ?? [])
          .filter((item) => /^video\/webm/.test(item?.type) && item.height >= 240)
          .sort((a, b) => Math.abs(a.height - 480) - Math.abs(b.height - 480))[0];
        original = https(rendition?.src, ['upload.wikimedia.org']) ?? original;
      }
      if (original) original.search = '';
      const item = safeMedia({
        kind, title: String(page.title ?? '').replace(NAME, '').replace(EXTENSION, '').replace(/_/g, ' '),
        src: original?.href, thumb: info?.thumburl, page: info?.descriptionurl,
        license: info?.extmetadata?.LicenseShortName?.value, author: info?.extmetadata?.Artist?.value,
      });
      if (item) media.push(item);
      if (media.length >= count) break;
    }
    if (!media.length) return { text: `No ${kind === 'video' ? 'videos' : 'pictures'} found for “${query}” on Wikimedia Commons.`, via: 'direct', media };
    const lines = media.map((item, index) => {
      const credit = [item.license, item.author].filter(Boolean).join(', ');
      return `${index + 1}. ${item.title}${credit ? ` (${credit})` : ''} ${item.page}`;
    });
    return {
      text: `Shown to the user now, from Wikimedia Commons (they are freely licensed; credit the author when you mention one):\n${lines.join('\n')}`,
      via: 'direct', media,
    };
  }

  // What the tool step says in the thread, before and after it has run.
  function label(name, args, done) {
    if (name === 'find_media') {
      return `${done ? 'Found' : 'Finding'} ${args?.kind === 'video' ? 'videos' : 'pictures'} of “${String(args?.query ?? '').slice(0, 80)}”`;
    }
    if (name === 'web_search') return `${done ? 'Searched' : 'Searching'} “${String(args?.query ?? '').slice(0, 80)}”`;
    let where = String(args?.url ?? '');
    try { const url = new URL(where); where = (url.host + url.pathname).replace(/\/$/, ''); } catch { /* shown as given */ }
    return `${done ? 'Read' : 'Reading'} ${where.slice(0, 90)}`;
  }

  // Runs one tool call. Failures come back as text for the model, never as exceptions;
  // only the caller's abort is rethrown.
  async function run(name, args, signal) {
    try {
      const tool = { web_search: webSearch, fetch_url: fetchUrl, find_media: findMedia }[name];
      if (!tool) throw new ToolError(`unknown tool ${name}`);
      const result = await tool(args, signal);
      return { ok: true, text: result.text, via: result.via, ...(result.media?.length ? { media: result.media } : {}) };
    } catch (error) {
      if (signal?.aborted) throw error;
      return { ok: false, text: `Error: ${error instanceof ToolError ? error.message : 'the request failed'}`, via: null };
    }
  }

  return { TOOLS, run, label, privateName, unwrapSearchLinks, safeMedia };
})();

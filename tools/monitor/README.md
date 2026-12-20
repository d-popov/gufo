# gufo-monitor

A web page that shows what a running `gufo serve llm` is doing:

- the server state (Loading, Waiting, Reading prompt, Generating with its rate, Down);
- live decode and prefill rates;
- requests running and queued;
- cache reuse and draft acceptance;
- GPU busy, GTT memory, temperature and power, plus host memory and CPU;
- one row per session, grouped by served model when sessions report one;
- recent requests from the log;
- token and request totals;
- averages over the last 24 hours and 7 days ([Last 24 h / 7 days](#last-24-h--7-days));
- optionally, the server's named API keys with their usage, which an admin can
  create, edit and revoke ([API keys](#api-keys));
- optionally, a public portal where friends buy prepaid credits with USDC and create
  their own metered API keys ([Credits portal](#credits-portal)).

One Python process (standard library only, Python 3.10 or later) polls Gufo, sysfs and
`/proc` once per second and serves the pages on one listener: the monitor at `/monitor`
and, with `--billing-config`, the public credits portal at `/`. Any number of browsers
share those polls: `GET /api/state` returns a snapshot with history, and
`GET /api/stream` sends one Server-Sent Event per poll. The pages have no build step and
load nothing from other hosts.

The pages include a chat at `/chat` (**Chat** in the top menu) for the admin and, with
`--billing-config`, for approved portal users with a positive balance. It sends text and
image attachments through the monitor, so no API key reaches the browser. The admin chats
with the key in `--chat-key-file` (an inference key, such as the owner's), or else the
monitor's own `--gufo-key-file` key, which then must allow inference: a read-only
`access=monitor` key makes Gufo refuse chat, and the chat says so. A user chats with a server-held **Web chat** key, derived from
the admin token and listed with their keys, so those requests are metered and billed like
any other. Replies stream as they are generated, with the model's thinking when it has
any, and each reply shows its speed (tok/s), time to first token, token counts and, with
`--billing-config`, its price at the model's rates (the admin sees list prices; only
users are charged). The chat's running total (cost and tokens) stays in view above the
conversation. **Thinking** sets the model's reasoning effort (Default leaves it to the
server; Off, Low, Medium, High and Max are sent as `reasoning_effort`). Images attach with
the button or by pasting (Ctrl+V). Chats and projects belong to the signed-in account (the admin, or a portal
user), so the same account sees the same ones on every device. Each browser works from its own
database (IndexedDB), one per account, and the page never waits for the network: a change is sent
to the monitor about a second and a half later, and the monitor's changes are read on opening the
page, on returning to it, when the network comes back and every 45 s. Two devices editing one
chat or project: the later edit (by the device's clock) wins. A deleted one is remembered for 90
days so a device that was away learns of it. The monitor keeps them in `--chat-store`
(`~/.config/gufo-monitor/chats.sqlite`, mode 0600), up to 256 MiB and 20,000 items per account, a
chat up to 4 MiB and a project up to 256 KiB; **the admin can read that file, so the
conversations are not private from whoever runs the monitor**. Image bytes are never stored or sent.
The chat list shows the 200 most recent of the open project. If the monitor is older or sync is
off, chats stay in the browser alone; an unknown account gets an in-memory copy and no database. A reply keeps being written when the page goes to the background or loses its network (a phone
switching apps): the monitor generates it in a run that does not depend on the browser's connection,
and the page reads the rest when it is back, from the event where it stopped. **Steering:** a message sent while a reply is being written (the button reads *Steer*) is queued above the
message box and steers the reply. A model call under way is interrupted at once and what it wrote so far
stays; tool calls under way finish first, and the message follows their results. The reply then goes on from
it as a new answer below. Press **Stop** on an empty box to end the reply; queued messages that were never
delivered go back into the box. **Stop** ends the run
and the generation; a run nobody has read for three minutes is stopped too, and a finished one stays
readable for ten (kept in the monitor's memory only, for the user who started it). **Delete** removes the open chat,
after a second click to confirm. Image bytes are not kept. A project's Export still downloads its notes as a file.

**Markdown.** Replies are shown formatted: headings, bold, italics, strikethrough, inline code and fenced
code blocks, links, bullet and numbered lists (nested), quotes, rules and tables. Only `http`, `https`
and `mailto` links are made; an image becomes a link, since the page loads no pictures a model names;
raw HTML shows as text. Your own messages and errors stay as typed (`static/markdown.js`).

**Talk mode.** With Gufo's speech servers running, the admin's chat gets a **Talk** button: it listens through the
microphone, ends an utterance at a pause, sends it to speech recognition, sends the text as a chat message
(thinking off, and the model is told its reply is read aloud) and speaks the reply sentence by sentence as it is
written, then listens again. Tap Talk while it thinks or speaks to interrupt; tap it while it listens to stop.
The microphone is ignored while a reply is thought out and spoken, so use it half-duplex; headphones are not needed.
Run `gufo serve asr` and `gufo serve tts` (`~/.local/bin/gufo-speech` starts both in one container, on ports 1235
and 1236, plus the stock nine-voice TTS on 1237, with the text server's key file) and start the monitor with
`--asr-url http://127.0.0.1:1235 --tts-url http://127.0.0.1:1236 --tts-url http://127.0.0.1:1237 [--tts-voice plamen]`; the key is the admin's
`--chat-key-file`. Only Qwen3-ASR 1.7B and Qwen3-TTS 12Hz 1.7B (BF16 safetensors) work: Gufo does not load the audio
GGUFs of other tools. `--tts-url` may be repeated: each voice is spoken by the server that has it. Here one is a Bulgarian fine-tune of
Qwen3-TTS (voice `plamen`, see `tools/audio/tts_finetune`) and one the stock model (Ryan, Aiden, Vivian and others, native to English, Chinese,
Japanese and Korean; any voice speaks the model's other languages, best in its own). The language the chat has heard goes along with each reply;
a server that does not know it (the stock one has no Bulgarian) is asked again without it. The page needs a secure context for the
microphone (`localhost` or https).

**Editing and deleting messages.** Each finished message has small icons under it. The pencil on a message of yours opens it for
editing; *Resend* (or Ctrl+Enter) removes that message and everything below it and asks again with the new text and the images it
had. The bin deletes that one message and keeps all the others. Both wait while a reply is being written and are hidden in a shared
chat, whose history belongs to its room.

**Shared chats.** *Share* on the chat page (the admin's) turns the open chat into a room with a public link,
`GUFO_PUBLIC_URL/s/TOKEN`. Everyone with the link sees the same conversation, which the monitor keeps, and can write in it, press
Talk to speak to it and have replies read aloud, with no account and no sign-in. Pages poll it about every 1.5 s; a reply appears
as it is written, and every reply shows what it shows in your chat: its thinking, its tool steps (labels, code, result excerpts,
found media, drawn figures) and its stats line (tok/s, time to first token, tokens, tool calls). Each person is shown by a name
they choose (the model is told who said what), one reply is written at a time, and the room starts with the chat's whole text
(long messages whole; images, reasoning and tool steps of your earlier messages stay in your own chat), of which a visitor's page
shows the latest 200 messages and loads earlier ones on request, while the model reads the latest 40 (at most 60,000 characters).
You choose an expiry (1, 7 or 30 days, or never), a number of messages (default 100) and of speech requests (default 400).
`/shares` (profile menu, *Shared chats*) lists the links with their use and state, opens a room, **reads** a whole conversation,
**revokes** a link (it stops working at once) and removes revoked or expired ones.

The room *is* your chat. While the link is active the chat carries a banner, its own composer is off, and you continue it in the
room like everyone else; what is said there is added to the chat's history after your messages, replies with their thinking,
steps (figures as a count, like any kept chat) and stats. Your original messages are never rewritten (they keep their images,
reasoning and every field), and the server refuses any device's copy that would remove the mark or overwrite the room. Revoking
frees the chat with everything said in the room in its history; deleting the chat ends its room.

**Tools and effort in a room.** The room uses the browser tools you enabled for the chat (web search, fetching pages, finding
media, library search and pages, Python) and the chat's reasoning effort, as they were when you shared it and as you change them
while it is shared. Visitors see which tools are on but cannot change them; each visitor may pick the effort of their own
messages (*Owner's default*, none, low, medium, high, max). The library's tools are offered only when you tick them and the
monitor has a library, and then every visitor can search and read your **whole** library through the link (its own route,
`POST /api/share/TOKEN/library` with `{name, arguments}`, answered like `/api/library/call`); treat such a link like a password
to the library. Only those two read-only tools are reachable: not `list_library`, no other library route, no change, no `/mcp`.
The tools run where they run in your chat, in a browser: the browser of the visitor who asked. The model asks for a tool, that
visitor's page runs it (web requests from their browser, library calls through the link, Python in their browser's sandbox, its
runtime served under the link while the room offers Python) and sends the results back for the next model round, up to 6 rounds
a reply, the last one may not call tools (they stay in its request, with `tool_choice` none); everyone else watches the steps and the answer appear in the room. The monitor offers the model
only the room's tools, takes back only well-formed calls of them with their results (sizes capped), and only from the page that
asked (each reply has its own secret turn), counts the rounds, writes the reply, the thinking and the stats itself (from the
model's own usage
report, not the page's), and keeps the steps a page reports only after checking them (known tools and states, texts clipped,
media only from Wikimedia's hosts, at most 4 PNG figures a step and 6 MiB a reply, served from the link; library steps keep only
their text). A reply waits while its
tools run; if its asker goes quiet for 5 minutes it is finished as it is, and their Stop finishes it at once. The share page may
therefore read https sites and show Wikimedia media, like the chat page.

What a link allows is only that: the shared conversation, the model, the room's tools, your saved voice, and the limits. A
visitor gets no key, none of your other chats, projects or memory, nothing of your library beyond the two tools above when you
enable them, and nothing of the monitor: every other route still answers 401 to them. The monitor builds each request to the
model itself from the conversation and a whitelist (plain text and the reply's own tool calls; no system messages, images or
model choice; the tools and efforts above only; answers capped at 8192 tokens a round), speaks with your voice, and caps message
count and size. A link is rate-limited (6 messages, 120 later rounds, step reports and library calls, and 24 speech requests a
minute; only a message counts against its message limit), at most 2 model rounds stream
and at most 2 speech requests run for all links at once (another gets "busy" at once and costs its link nothing; a reply waiting
for its tools holds no place), and an address that tries many wrong links is slowed down. Wrong, revoked and expired links answer
the same 404, and the log shows only the first four characters of a token. The costs are yours: guests use your inference key
and the GPU, and nothing is billed to the credits portal. Treat a link like a password: whoever has it can read and write in the
room until it ends. `--shares-file` holds them (mode 0600); without `GUFO_PUBLIC_URL` the links point at this machine's own
address. A file from an earlier version is carried over, its logged conversations included.

`--asr-ignore-language chinese` (repeatable) treats an utterance the recognizer hears as that language as noise: no text comes
back and talk mode keeps listening. Qwen3-ASR names breath and random sounds as Chinese often enough for this to matter.

**Language.** Speech recognition names the language of every spoken message. A chat keeps its language: the first one
heard is assumed to continue (or English), a message in English does not change it but is answered and spoken in
English, and a different language takes over only on its second message in a row or in a long one (eight words). The
language shows beside the controls and the model is told it. `/lang bulgarian english` names the languages the chat
uses and then only those are assumed (`/lang auto` goes back to detection, `/lang` shows it). It is per chat and syncs
with it. Qwen3-ASR has no Bulgarian: it hears it as Macedonian, which `/lang bulgarian` corrects for the model and the
voice; the transcript itself still has Macedonian spelling.

The voice and speed are the account's, set on the **Voice settings** page (profile menu, `/voice`): pick a default voice
from the ones the speech servers list (grouped by native language), optionally a different voice for any language, pick a speed, play a sample of any text, and save. They are kept on the server, so
every device speaks the same, and the chat itself has no voice controls. The page also names the speech models in
use. The server speaks at 1.0 only, so speed is playback rate and the pitch moves a little with it. Every finished
reply has a small speaker button that reads it aloud in the saved voice and speed (press again to stop), so a typed
conversation can be listened to without Talk. Routes: `GET /api/chat/voice` (models, voices and the saved choice),
`PUT /api/chat/voice-prefs` (`{voice, speed, language_voices?}`), `POST /api/chat/transcribe` (a WAV body) and `POST /api/chat/speak`
(`{text, voice?, language?}` answers a WAV; transcribe answers `{text, language}`). `static/talk.js` holds the logic,
`static/language.js` the chat's language, `static/voice.js` the settings page.

**Projects.** The first box in the toolbar picks a project: a folder of chats that share two
plain Markdown notes, both editable in the **Project** panel.

- **Guidelines**: rules for the model in every chat of the project, like a `CLAUDE.md`.
  You write them; **Draft guidelines** writes a first version from a sentence about the
  project and refines what is there. Edits apply to the next message, even in an open chat.
- **Memory**: what the model remembers from the project's chats. It updates itself when you
  leave a chat with new answers (or open another project), after a minute without activity
  once a reply is done, and on **Update memory from this chat**; the model is asked to merge
  the new conversation into the notes (at most 400 words), at the cost of one short request
  each time, billed like any other. Untick *Update when I leave a chat* to keep it manual.
  A chat keeps the memory it started with, so an update never changes the start of its
  prompt and forces it to be read again; new chats get the updated one. If you edit the
  memory while an update runs, your edit is kept.

Both go to the model as one system message ahead of the conversation. **Export .md** downloads
the two notes as one file with `# Guidelines` and `# Memory` headings; **Import .md** reads
such a file back (a file with one heading replaces only that note). Deleting a project keeps
its chats, which move to *No project*.

The **Tools** menu above the message box chooses what the model may use (nothing by default;
the choice is remembered). The chat sends the model only the ticked tools, with a short system
note, runs its tool calls itself, and sends what they found back until it answers (at most
six model calls per message, each billed like any other). A tool the model asks for that was
not ticked is refused. **Stop** cancels the reply and whatever its tools were doing.

**Web search** and **Read pages.** Every web request is made by your browser; the inference
server and the monitor fetch nothing. A browser can only read a response when the site allows
it (CORS), so `fetch_url` asks the site directly, without cookies, and works for Wikipedia,
GitHub, Hacker News and other public APIs. A site that does not allow it, and every search,
is read through the public reader [r.jina.ai](https://r.jina.ai) (a search tries DuckDuckGo, Brave, Bing and DuckDuckGo
Lite in turn until one returns results, and asks first those the reader has not just refused; it blocks an engine for
everyone when it sees abuse), which then sees that URL or query; those steps are labelled "via r.jina.ai" in the
thread, and it limits anonymous use to about 20 requests a minute. Set `READER` to `''` in
`static/webtools.js` to use only sites that allow direct reads (and no search). Local,
private and IP-address URLs are never fetched, and page text is marked as untrusted in the
system note. Only the chat page and a shared chat's page may connect to https sites
(`connect-src 'self' https:`); every other page keeps `connect-src 'self'`.

**Pictures and video.** With **Pictures and video** ticked, the model can ask `find_media` for
freely licensed photos or short clips on [Wikimedia Commons](https://commons.wikimedia.org),
asked from your browser like the other web tools. They appear in the thread as a grid of
thumbnails, each linked to its Commons page with its license and author; videos play in place, from Commons' VP9 WebM rendition nearest 480p (about 1 MB per second, instead of an original that can be 100 MB). Commons has no H.264 rendition, so a browser without WebM/VP9 support (iOS before 17.4) cannot play them inline: the caption link opens the file on Commons.
The model names what to look for and gets titles, credits and page links back; it never supplies
an address, and the page draws only files on `upload.wikimedia.org` and `thumb.wikimedia.org`,
which are the only image and media hosts the chat page's (and a shared chat's page's) CSP allows. Nothing is hosted or
copied by the monitor. Pictures are loaded straight from Wikimedia by your browser and are
re-fetched when a saved chat is reopened. Commons holds photos and clips, not every
web image; search results from the open web are not shown as pictures.

**Python** runs the model's code in your browser, in a sandbox, and shows the charts it
draws (matplotlib) under the step, each with a **Save PNG** link. numpy, pandas and
matplotlib are there; variables stay between calls until the box is reset by a timeout (30 s)
or **Stop**. It needs the Pyodide runtime (CPython in WebAssembly), which is not in the
repository: run `python3 tools/monitor/fetch-pyodide.py` once (about 30 MB, pinned and
checked against SHA-256 sums; it adds no host to the page's policy) and restart the monitor.
Until then the menu shows Python as not installed. The first use downloads the runtime into
the browser, which then keeps it. The box is a module worker, `static/pyworker.js`, served
with a policy of its own, `default-src 'none'; connect-src 'none'`, so the model's code has
no network (not `fetch`, `XMLHttpRequest`, `WebSocket` or the prototype's `fetch`), no
cookies or storage of the monitor, and no files of the host. The page hands it the runtime's
files, which only signed-in chat users can download, and visitors of a shared chat whose room offers Python, under its
link. Figures are not kept after a reload of your chat; a room keeps them (see Shared chats).

## Library

A private library of Markdown pages, kept on this server in `--library-dir` (default
`~/.config/gufo-monitor/library`): `pages/*.md` are the truth (plain files, front matter, wiki
links `[[slug|text]]` that Obsidian reads too), `sources/` keeps the original PDFs and texts,
and `index.sqlite` is a cache rebuilt from the pages (SQLite FTS5, BM25 over sections, plus the
link graph). Edit pages by hand or with `PUT /api/library/pages/SLUG`; the index follows within
two seconds.

**Building it (admin).** The **Library** panel of `/monitor`, or `POST /api/library/ingest`
with `{"text": …}` or `{"pdf_base64": …}` and optional `title`, `filename`, `tags` and `digest`,
files a document and answers `{"job": ID}`; `GET /api/library/jobs/ID` shows the log and result.
The same document (by hash) replaces itself. With `digest` (the default) the model, with the
admin's chat key and model, reads up to 6 windows of 20 000 characters and returns a title, a
summary, tags and up to 12 concepts per window; each concept becomes a page of its own (or gains
the new source in its `## Sources` list when a concept page already answers to the name). A model
that cannot answer only costs the digest: the document is filed anyway. PDF text comes from
poppler's `pdftotext`, which must be installed; a scanned PDF has no text layer and is refused.

**Linking.** Every added or saved page has its plain mentions of other pages' titles and aliases
turned into links (first mention per page; never inside code, headings, links or addresses), and
every other page that mentions its names gets the link too. A name two pages answer to is not
linked. `POST /api/library/relink` re-links the whole library; deleting a page turns the links to
it back into text.

**Reading.** `GET /api/library/search?q=` (every word first, any word if none has all),
`GET /api/library/pages[?kind=]`, `GET /api/library/pages/SLUG?offset=&limit=` with the page's
links and backlinks. In the chat, the Tools menu has **Library search** and **Library pages**
(admin only; a room offers them when you enable them for its chat, see *Shared chats*); the page calls `POST /api/library/call`
with its session, so the model never
sees a token. A tool call is shown in the thread like any other and the system note tells the
model to keep library text out of web searches and URLs.

**MCP.** `POST /mcp` is a Streamable HTTP MCP server (stateless, JSON responses) with the tools
`search_library`, `read_library` and `list_library`, running the same code as the routes above.
It takes only the **library token**, shown in the panel (`GET /api/library/token`): a read-only
bearer derived from the admin token that opens `/mcp` and the library's read routes and nothing
else, so a client never holds the admin token or an inference key. It changes when the admin
token does. A request with a foreign `Origin` is refused.

**Privacy.** The files and index stay on this server. What a tool returns goes to the model
that is answering (the local Gufo, unless you point the chat elsewhere), and a model that is
also allowed web tools could copy private text into a search query: untick the web tools for
library chats when that matters. Library text is untrusted data to the model, like web pages.

## Run

```sh
python3 tools/monitor/gufo-monitor.py --gufo http://127.0.0.1:8080
```

Open `http://127.0.0.1:8099/?admin`, or choose **Admin sign-in** in the profile menu.
Enter the admin token in the portal's **Admin** authentication tab; the shared header
then links to the monitor (`/monitor`). If the token file does not exist, the monitor creates it on first start at
`$XDG_CONFIG_HOME/gufo-monitor/admin-token` with mode 0600. The monitor is the admin's
alone: nobody else sees it, from any host, and the admin sign-in lasts 12 hours, or 30 days
with **Keep me signed in** ticked (off by default; the token never leaves the sign-in form
either way). When it ends, the open monitor page says so and links to the sign-in. Portal
accounts stay signed in for 30 days.

Scripts send the admin token as `X-Admin-Token: <token>` or
`Authorization: Bearer <token>`.

| Option | Default | Meaning |
|---|---|---|
| `--gufo URL` | `http://127.0.0.1:8080` | Gufo base URL |
| `--gufo-key-file FILE` | none | file holding the server's `--api-key`; read and used only by the monitor |
| `--asr-url URL`, `--tts-url URL` | off | `gufo serve asr` and `gufo serve tts` servers (`--tts-url` may repeat); both turn on the chat's talk mode (the admin's) |
| `--tts-voice NAME` | a voice native to the language, else the first | the voice used where an account has chosen none (a CustomVoice speaker such as `ryan`, or a registered clone) |
| `--chat-key-file FILE` | the monitor's key | file holding an inference key for the admin's chat; keeps `--gufo-key-file` read-only |
| `--chat-model NAME` | the first served model | the model the chat page selects until a user picks another; the page then remembers that choice in the browser |
| `--chat-store FILE` | `~/.config/gufo-monitor/chats.sqlite` | where every account's chats and projects are kept, so they follow the account between devices |
| `--bind`, `--port` | `127.0.0.1`, `8099` | listen address of the monitor and the portal |
| `--log-source` | `none` | `podman:CONTAINER`, `file:PATH` or `none` |
| `--log-since` | `1h` | podman log backlog read at start |
| `--log-utc` | | `file:` log timestamps are UTC (Gufo inside a container) |
| `--poll`, `--history` | `1`, `900` | poll interval and sparkline window, seconds |
| `--gpu-card` | `auto` | DRM card, for example `card1` |
| `--show-clients` | | show client ids from the log |
| `--secure-cookie` | | always mark the sign-in cookies `Secure` |
| `--keys-file FILE` | none | the server's `--api-key-file`; enables the API keys section |
| `--admin-token-file FILE` | `$XDG_CONFIG_HOME/gufo-monitor/admin-token` | admin token, the only way into the monitor: browser sign-in, scripts, keys and accounts; created if missing |
| `--management-config FILE` | `~/.config/gufo-monitor/management.json` | Models page: downloads and serving profiles; off while the file is missing |
| `--gateway-port N` | off | one OpenAI-compatible endpoint for every text model ([One endpoint](#one-endpoint-for-every-model)) |
| `--gateway-bind ADDRESS` | `--bind` | listen address of the gateway; `0.0.0.0` reaches the LAN while the page and the portal stay on `--bind` |
| `--billing-config FILE` | none | enable the credits portal ([Credits portal](#credits-portal)); needs `--keys-file` |
| `--env-file FILE` | `.env` next to the script if present, else `$XDG_CONFIG_HOME/gufo-monitor/.env` | settings such as `GUFO_PUBLIC_URL` ([Public URL](#public-url-env)); a missing default file is fine |
| `--stats-file FILE` | `$XDG_CONFIG_HOME/gufo-monitor/stats.sqlite` | hourly sums for the last 24 h / 7 days tile; created (mode 0600) if missing |

Without `--log-source`, the recent-requests table and the request counts stay empty.
Everything else works.

A systemd user unit, as `~/.config/systemd/user/gufo-monitor.service`:

```ini
[Unit]
Description=gufo-monitor

[Service]
ExecStart=/usr/bin/python3 /path/to/gufo/tools/monitor/gufo-monitor.py --gufo http://127.0.0.1:8080 --gufo-key-file %h/.config/gufo/api_key --log-source podman:gufo
Restart=on-failure

[Install]
WantedBy=default.target
```

## Models and serving

The Models page is the admin's: sign in as admin and choose **Models** (the same
session works through the public host). It exists while the management
configuration file does, by default `~/.config/gufo-monitor/management.json`;
`--management-config` only moves that file.

```json
{
  "gufo_command": ["/usr/local/bin/gufo"],
  "runtime": {
    "podman": "/usr/bin/podman",
    "storage_root": "/data/podman/storage",
    "tmp_dir": "/data/tmp",
    "image": "localhost/gufo-build",
    "repo": "/src/gufo",
    "rocm": "/home/me/rocm/install",
    "keys_dir": "/home/me/.config/gufo/keys",
    "model_roots": ["/data/llm"],
    "log_dir": "/home/me/.local/state/gufo",
    "binaries": {"local": "/src/gufo/build/release/gufo", "merged": "/src/gufo/build/release-merge/gufo"},
    "llama_binaries": {"llama-13171": "/data/build/llama.cpp/llama-server"}
  }
}
```

`gufo_command` is a trusted local argument vector beginning with an absolute
executable path. It can be a container command prefix. The monitor appends
`model list --json` or `model install ID`; it does not accept a repository URL,
shell command or launch argument from the browser. The catalog shows Gufo's
model store, not other tools' caches. Set `GUFO_MODELS_DIR` on the command's
environment to choose where Gufo stores downloads. A model installed from the
catalog is available to profiles but is not started automatically.

`runtime` is the trusted launch environment every profile shares: the
container image, the mounted source tree, ROCm and API-key directory (all
read-only), the model roots, the Gufo builds a profile may choose from, the
log directory and, optionally, the `podman` path and storage, `runroot`,
`tmp_dir` and `unit_dir` (default `~/.config/systemd/user`). `profiles_file`
(default `profiles.json` beside the configuration) holds the profiles the page
saves; do not edit it while the monitor runs.

A **serving profile** replaces a launcher script. On the Models page, **New
profile**, **Edit** and **Copy** set:

- the Gufo build, the model file, an optional vision projector, the
  speculative mode (`mtp`, `dflash2`, `dspark`) and its draft model;
- the port and the sessions, as one row per session class (model alias,
  session count, context such as `128K`, `1M` or `131072`; rows can be added
  and removed, and the form shows the total). A single row without an alias
  is a plain session count and context;
- the RAM cache, request queue limits, the number of finished requests kept
  for the admin's request content, and further Gufo flags (the flags the
  fields own, `--trace` and `--cache-disk` are refused). Give a Flash-Next
  profile a RAM cache of at least the bytes its largest context needs
  (about 30 KB per token: 7 GiB for 192K, 8 GiB for 256K). With a 1 GiB cache a
  prompt above roughly 118K tokens failed prefill with "state page access
  failed" and could hang the GPU; 135K and 175K tokens passed with 7 GiB;
- or, for a **speech** profile, up to four `gufo serve asr` and `gufo serve tts`
  servers with their ports and model directories, run in one container.

A text profile can also start a **companion**: a second model in the same
container, on its own port, started once the first is listening. The container
ends when either exits, so a companion that fails to load takes the first model
down too. The companion is normally another `gufo serve llm`. For a model Gufo
cannot load yet, choose a build from `llama_binaries` (optional) instead: the
companion is then `llama-server` with its directory mounted read-only, one
session row (model alias, sessions, context per session) whose sessions share
one KV pool (`--kv-unified`, so one may use more than its share while the
others are short), the extra flags (such as `--temp 1.0`), and no speculative
decoding. It accepts only the keys in `keys_dir/llama_api_keys`, one per line,
so keep that file to the keys that may use it. Gufo's per-key model limits do
not apply there.

Model files and directories are offered from the model roots; every path
must resolve under a model root, so the browser never supplies a command line.
Each profile row shows the exact `podman run` command and its log file.

Saving a profile writes `gufo-ID.service` into `unit_dir` (a file that
gufo-monitor did not generate is never overwritten) and reloads systemd. A
running profile picks up changes when it is next started. **Start** checks the
profile's files first, then stops any running profile that publishes one of the
same ports (a speech profile does not stop a text profile), then starts the
unit. It never stops an external server. **Stop** works in any state, including
a profile still loading or restarting after a crash, and on a stopped profile
whose container is still there. It stops the unit, removes the container (which
runs outside the unit's cgroup, so a stop that times out would otherwise leave
the server and its memory behind) and reports an error if it still exists.
Delete is allowed only for a stopped
profile and removes its unit. Text profiles log to `gufo-llm.log` and speech
profiles to `gufo-speech.log` in `log_dir`; the previous run is kept as `.1`.
After systemd starts a profile, the **Serving** section reports actual
readiness and context limits from Gufo, separately from the service state.
Memory is not reserved by the page: Gufo itself refuses requests when too
little RAM is free, so start only combinations that fit.

Downloads run in the background. You can follow their output or cancel a
download from the job list. Job history is kept until the monitor restarts.

### One endpoint for every model

Each text profile, and each companion model in one, is its own Gufo server
on its own port. With `--gateway-port N` the monitor also listens on `N`
(on `--gateway-bind`, default `--bind`) as one endpoint for all of them.
Point a harness at `http://127.0.0.1:N/v1`:

- `GET /v1/models` lists the models of `--gufo` and of every text profile's
  ports, as the request's own key sees them. Stopped servers drop out, and
  when two servers list the same ID, `--gufo`'s is kept.
- Every `POST` goes to the server that lists the request's `model`, with the
  client's `Authorization` unchanged, so each server's per-key model access
  still applies. Streamed answers pass through event by event. A model no
  running server lists is a 404 (`model_not_found`).

The endpoint is up only while the monitor runs; the servers' own ports keep
working without it.

The gateway adds no authentication of its own: each server decides on the key
it is sent. `--gateway-bind 0.0.0.0` makes the endpoint reachable from the LAN
while the page, the portal and the admin sign-in stay on `--bind`; use it only
when the servers behind it require keys.

## Where the numbers come from

- **Decode and prefill tok/s:** from `/slots` polls (`next_token[0].n_decoded` and
  `n_prompt_tokens_processed`) for each session, summed over sessions. A session's
  decode rate covers its current request from the first generated token, up to the last
  30 s. It appears once that span reaches 3 s, because shorter spans are skewed by the
  partial first poll interval and by speculative bursts. Until then the pill shows
  "Generating" without a rate, and the session is left out of the total. The token
  counters in `/metrics` only grow when a request completes, so they cannot give a live
  rate.
- **Performance %** (beside the model names, while a session runs): the summed prefill
  rate over the best prefill rate plus the summed decode rate over the best decode rate,
  in percent. The bests are the highest rates a session reached while it was the only one
  running (the 30 s smoothed rates above), kept in `--stats-file` and so across restarts.
  Example: prefill 500 of 1500 tok/s (33.3 %) plus decode 30 of 50 tok/s (60 %) is
  93 %. One session alternates between the two and stays near 100 %; less means
  sessions or settings cost throughput, more means sessions overlap profitably. Nothing
  is shown until a single session has run. The bests are server-wide, not per model, and
  are not lowered by a slower build or model: delete the `peak_prefill_tps` and
  `peak_decode_tps` rows of the `meta` table to start again.
- **Cache reuse and draft acceptance:** `/metrics` counter differences over the last
  5 minutes, so they cover completed requests only. A counter that drops means Gufo
  restarted, and the next poll starts a new baseline.
- **Recent requests:** the `event=completed` lines of Gufo's log. Only the fields the
  table shows are kept. Prompts and outputs are never read, and client ids appear only
  with `--show-clients`.
- **Images:** requests with images carry `images`, `image_tokens`, `image_bytes`,
  `image_px`, `image_px_hits`, `image_px_misses`, `encoder_images`, `encode_ms` and
  `image_tokens_reused` on their completed line. The recent-requests table then shows an
  **Images** column (`2 img · 3.1k tok · 410 ms enc`, the rest in its tooltip), empty for
  text requests. The pixel cache holds decoded and resized pixels only: a hit skips
  decoding, not the vision encoder, which runs unless continuation reuses the image's
  tokens. The 24 h / 7 d tile shows the average encoder time per image request. A field
  Gufo does not log (older builds log none) shows as nothing, never as 0.
- **Telemetry:** from `/sys/class/drm/cardN/device` (`gpu_busy_percent` and
  `mem_info_gtt_*`), its `amdgpu` hwmon (temperature, power, clock), `/proc/meminfo` and
  `/proc/stat`.

### Last 24 h / 7 days

The last tile shows the headline figures over two windows: decode tok/s (the big
number), prefill tok/s, tokens/h, image encoder ms per image request and, with
`--billing-config`, revenue/h and revenue/day (users plus our own requests). The portal's **Usage** tab (admin) lists every other figure below. **24 h** is the current UTC hour and the 23
before it, **7 d** the current hour and the 167 before it (so a window spans between
N − 1 and N hours). The data are hourly sums in `--stats-file`, a SQLite file (WAL,
mode 0600) separate from billing, kept 8 days. The page reads them from
`GET /api/stats/long` (admin only, like `/api/state`) once a minute.

- **Requests:** completed inference requests from the log, `POST /v1/...` (the probe
  and monitoring routes of the recent-requests table never count). Each counts once,
  by its log id and time (`request@t`), however often the log is replayed: by a
  restarted tail, a restarted monitor or the backfill.
- **Decode tok/s** (the big number, 24 h, with 7 d beside it): generated tokens over the
  time spent decoding them, Σ `generated_tokens` / Σ (`generated_tokens` /
  `decode_tps`), over requests that report a `decode_tps`. A long answer weighs more
  than a short one, unlike a mean of per-request rates.
- **Prefill tok/s:** the same with `prefill_tokens` and `prefill_tps`.
- **Tokens/h:** generated tokens over the hours the window has log data for. A
  utilization figure, not a rate: idle hours lower it.
- **Serving time %:** the share of the 1 s polls with at least one request running or
  queued. Summed request durations would overcount concurrent requests.
- **GPU busy %, GPU power W:** means of the polled `gpu_busy_percent` and power.
- **Revenue/h, Revenue/day:** what portal users paid for usage (`usage` ledger debits)
  plus our own requests (keys outside the portal, valued at the prices of the moment and
  never charged), in the rolling last 24 h or 168 h, divided by the window's hours (×24
  for a day), so an idle or young window averages low. The tile shows the sum; the
  Usage tab also lists users and internal separately. Without `--billing-config` the
  revenue is `null` and the rows show `—`.
- **Errors:** requests with status 400 or above. **Cache reuse %:** Σ `cached_tokens` /
  Σ `prompt_tokens` (a prompt's tokens include its cached ones).
- **Image enc ms/req:** Σ `encode_ms` over the requests with images that report it,
  divided by their number; `—` without any. `/api/stats/long` also has the sums
  `image_requests`, `images`, `image_tokens`, `encoder_images`, `encode_ms` and
  `image_tokens_reused`. Stores from before these columns gain them on start (0 in
  older hours).

Coverage, in the Usage tab under the table: **log since** the first log line the store has seen, when
that is later than the 7-day window's start, and **GPU *a* / *b* h sampled** when the
polls cover less than the windows. Request figures are averaged over the covered hours
only (tokens/h), or are sums of what the log holds; GPU figures and serving time come
from the live monitor only and cannot be backfilled, so they start when the monitor
(with this store) first ran and have gaps while it was stopped.

**Backfill:** with `--log-source file:PATH`, when the store's log data start later
than 7 days ago (a new store, or a young log), the monitor reads `PATH.1` (if present)
and `PATH` from their first lines once at start, in a background thread, through the
same count-once path; only the fields of the recent-requests table are read. Requests
older than 8 days are skipped. A `podman:` source has no backfill: its data start with
the `--log-since` backlog.

Pending sums are written once a minute (and on Ctrl-C), so stopping or a crash loses
at most a minute of GPU samples; its requests count again when the restarted monitor
re-reads the log.

## API keys

With `--keys-file`, the page lists the named keys of Gufo's `--api-key-file`. For each
key it shows its access, its models and its usage from the log: requests, prompt,
cached and generated tokens, errors and last use. It also reports whether Gufo
applied the latest version of the file.

After signing in as admin (**Admin sign-in** in the profile menu, on either page), you
can, on either page:

- create a key: inference or monitoring only, all models or chosen models. The page
  shows the new token once; the file stores only its SHA-256 digest;
- change a key's access or models;
- revoke a key. Its clients are refused within about a second, when Gufo re-reads
  the file. The last key cannot be removed, because Gufo refuses a file without keys.

Edits keep comments and other lines, and replace the file atomically. If Gufo runs in
a container, mount the file's directory, not the file itself, so Gufo sees the
replaced file:

```sh
podman run ... -v ~/.config/gufo/keys:/keys:ro ... gufo serve --api-key-file /keys/api_keys llm ...
python3 tools/monitor/gufo-monitor.py --gufo http://127.0.0.1:8080 \
  --gufo-key-file ~/.config/gufo/monitor_key --keys-file ~/.config/gufo/keys/api_keys \
  --log-source podman:gufo
```

The monitor's own Gufo key can be a monitoring key (`access=monitor`): it only needs
`/ready`, `/v1/models`, `/props`, `/slots` and `/metrics`. Make it `access=admin` to use
**Request content** (below); an admin key reads the same routes and cannot submit work.

## Request content

The **Request content** section of `/monitor` lists what Gufo holds with `--peek-sessions N`:
the queued and running requests and the last `N` finished ones (a first-in, first-out history),
each with the client, token counts, the end of its prompt and the text generated so far. Tick
**Show content** to fetch it (every 2 s, only while ticked); the monitor relays Gufo's
`GET /v1/admin/sessions` through `GET /api/sessions` (admin sign-in only) and stores nothing.
Gufo answers only an `access=admin` key: with any other the section says what to change.
The text is the admin's to read: it is the users' conversations.

## Credits portal

With `--billing-config`, the same listener also serves a public portal at `/`. Friends
sign up there, the admin verifies and approves them, and each approved account gets a
one-time signup credit. Users top up with USDC from a browser wallet, on Solana
(Phantom, Solflare, Brave Wallet) or Base (MetaMask), and create their own Gufo API
keys. Every completed request of their keys in Gufo's log is debited from their
balance. When the balance reaches zero, their keys leave Gufo's `--api-key-file`; a
deposit or an admin credit puts them back.

Public routes are `/`, `/static/*` and `/api/portal/*` (plus the admin sign-in,
`POST /api/admin/login`); they never expose monitor data. `/monitor` and every other
`/api/` route are the admin's alone: a signed-in portal user sees only their own account,
keys and requests, never the monitor. The portal needs no SMTP server: the
verification link is shown to the admin, who sends it on, or verifies the address with
one click after checking who signed up.

Both pages use the neutral **AI Inference** brand with an original geometric owl mark
and share one header: links to the portal and the monitor (the latter only when signed
in as admin) and the profile menu. The menu offers **Sign in**, **Sign up** and
**Admin sign-in** when signed out, and the account's email, status and balance with
**Sign out** when signed in. Authentication uses a centered portal card with
keyboard-accessible **Sign in** and **Sign up** tabs (`/?signin`, `/?signup`).
The **Admin** tab is hidden by default: **Admin sign-in** in either page's profile
menu (or `/?admin`) reveals it and focuses the token field. It stays open while
focus moves within the whole authentication card, including the submit button.
Moving focus outside the card, selecting another auth tab, or pressing Escape
dismisses Admin and clears its token and error; Escape returns focus to the profile
button. A signed-in user's auth card is hidden again on dismissal. Without the
credits portal, the profile menu still opens Admin sign-in. Signed in as admin,
the portal page shows an **Admin**
area with tabs: **Accounts** (sign-ups, verification links with **Verify**, balances,
wallets and keys; approve, reject, suspend, credit), **API keys** (all keys of
Gufo's key file), **Pricing** (the editable price list, see [Pricing](#pricing)),
**Usage** (internal vs user costs, see [Usage](#usage-admin-only)) and **Deposits**
(the receiving wallet audit, see [Deposit audit](#deposit-audit-admin-only)). The
monitor page shows the same panels.

The pages share a responsive light/dark design system and a local subset of Lucide
SVG icons (`static/icons.js`), rendered through DOM APIs without fonts, external
requests or inline scripts. Icons accompany text labels, with `currentColor` strokes.
The geometric brand mark and favicon are original; Lucide's ISC and Feather-derived
MIT notices are retained in `licenses/lucide.txt` and `THIRD_PARTY_NOTICES.md`.

### Setup

1. Run Gufo with an `--api-key-file` that holds your own key (the "owner" key) and
   mount its directory, as in [API keys](#api-keys). The monitor refuses to start
   billing if the file has no key besides portal keys, because Gufo refuses a file
   without keys and would keep serving the last ones.
2. Copy `billing.example.json` and `pricing.example.json` somewhere private and edit
   them ([Configuration](#configuration)).
3. Start the monitor with `--log-source` (metering reads Gufo's log), `--keys-file` and
   `--billing-config`:

   ```sh
   python3 tools/monitor/gufo-monitor.py --gufo http://127.0.0.1:8080 \
     --gufo-key-file ~/.config/gufo/monitor_key --keys-file ~/.config/gufo/keys/api_keys \
     --log-source podman:gufo --billing-config ~/.config/gufo-monitor/billing.json
   ```

4. Put your public URL in `tools/monitor/.env` ([Public URL](#public-url-env)) and
   publish the monitor's port, for example through a
   [Cloudflare tunnel](#cloudflare-tunnel). Gufo's own API needs its own route at
   `GUFO_API_URL`.
5. On the portal page, sign in as admin from the profile menu. **Accounts** lists
   sign-ups, their verification links, balances, wallets and keys; it verifies,
   approves, rejects, suspends or credits accounts.

### Public URL (.env)

Verification links, wallet-link messages and the API URL shown to users are built from
settings, never from a request's `Host` header. Copy `tools/monitor/env.example` to
`tools/monitor/.env` (git-ignored) or `$XDG_CONFIG_HOME/gufo-monitor/.env`, or pass
`--env-file FILE`. The file holds `KEY=VALUE` lines with `#` comments and optional
quotes; nothing is expanded. Variables in the process environment win over the file.

| Variable | Default | Meaning |
|---|---|---|
| `GUFO_PUBLIC_URL` | `http://<bind>:<port>` | the public URL of the monitor's listener, e.g. the tunnel's `https://gufo.example.com`; `http` or `https`, host only, trailing slash dropped |
| `GUFO_API_URL` | `GUFO_PUBLIC_URL` + `/v1` | Gufo's public OpenAI-compatible URL, shown to users. The monitor does not proxy `/v1`: route it to Gufo in the tunnel or use Gufo's own hostname |

The billing config still accepts `public_base_url` and `api_base_url` as fallbacks
when these variables are unset.

### Cloudflare tunnel

A tunnel publishes the monitor without opening a port. For a quick test:

```sh
cloudflared tunnel --url http://127.0.0.1:8099
```

prints a random `https://….trycloudflare.com` URL; put it in `GUFO_PUBLIC_URL` and
restart the monitor. For a fixed hostname, create a named tunnel and route it, with an
ingress rule for Gufo's API if users should reach it through the same hostname:

```yaml
# ~/.cloudflared/config.yml
tunnel: gufo
credentials-file: /home/you/.cloudflared/<tunnel-id>.json
ingress:
  - hostname: gufo.example.com
    path: ^/v1/
    service: http://127.0.0.1:8080
  - hostname: gufo.example.com
    service: http://127.0.0.1:8099
  - service: http_status:404
```

Keep `--bind 127.0.0.1`: `cloudflared` connects from loopback. Requests through it carry
`CF-Connecting-IP` and `X-Forwarded-*`, so sign-in rate limits count the visitor's
`CF-Connecting-IP`, and cookies are `Secure` because Cloudflare sends
`X-Forwarded-Proto: https`. A loopback connection gets no special trust: the tunnel
makes every request look local, so the monitor admits the admin only, whoever connects.

### Configuration

`--billing-config` is a JSON file; relative paths in it are relative to the file.

| Field | Default | Meaning |
|---|---|---|
| `db` | required | SQLite database (created; keep it private and backed up) |
| `pricing` | required | prices file, below |
| `signup_grant_micro` | `990000` | credit granted once on approval, micro-USD |
| `max_keys_per_user` | `5` | active keys per account |
| `model` | served model | default model displayed in the portal and its example prices; does not restrict key access |
| `solana` | absent: disabled | `rpc`, `receiver_owner` (your wallet), `receiver_token_account` (its USDC token account; optional, default: the wallet's associated USDC account), `mint` (USDC), `commitment` (`finalized`) |
| `base` | absent: disabled | `rpc`, `receiver` (your address), `usdc` (USDC contract), `confirmations` (`12`) |

Deposits are checked against your receiving account only: a Solana deposit counts when
the USDC balance of `receiver_token_account` grows in a successful transaction at the
configured commitment; a Base deposit counts when the USDC contract logs a `Transfer` to
`receiver` and the block has `confirmations` blocks on top of it. Public RPC endpoints
are rate limited; a private RPC URL works better for many users.

Without `receiver_token_account`, deposits go to the associated token account of
`receiver_owner` for `mint` (the address wallets use, as `spl-token address --owner`
shows). It may not exist yet, e.g. for a new wallet that never held USDC: the
transaction the portal prepares for a top-up then first creates it with the Associated
Token Account program's `CreateIdempotent`, the payer paying its one-time rent (about
0.00204 SOL; the portal says so before the wallet asks for approval), and the deposit is
accepted with "before" recorded as 0. An explicit `receiver_token_account` is used as it
is; if it does not exist, top-ups fail with `receiver_account_missing`, as only the
associated account can be created on the fly.

### Pricing

Money is integer micro-USD everywhere (1 USD = 1,000,000; USDC has 6 decimals, so one
USDC base unit is one micro-USD). Prices are micro-USD per 1M tokens:

```json
{"default": {"input": 225000, "cached_input": 22500, "output": 705000},
 "models": {"qwen3.8-flash-next": {"input": 225000, "cached_input": 22500, "output": 705000}}}
```

The defaults are $0.225 per 1M input tokens, $0.0225 per 1M cached input tokens and $0.705
per 1M output tokens. A request costs

```
ceil(((prompt_tokens - cached_tokens) * input + cached_tokens * cached_input
      + generated_tokens * output) / 1000000)
```

micro-USD, from its `event=completed` log line. Gufo's `prompt_tokens` counts the whole
prompt, so the cached part is billed only at the cached price. Requests with a model
listed under `models` use its prices; others use `default`. The portal shows users the
prices for its default displayed model (`model` in the config, else the primary served
model): its own entry when it has one, else `default`. Actual charges always use the
model in each completed request, not the portal's display default.

Portal keys default to **all inference models**, including both served session classes
and models added later; they never grant monitoring access. The billing database owns
their model restrictions and revocation state. Admin **Keys** edits (the existing
`PUT /api/keys/NAME` and `DELETE /api/keys/NAME` endpoints) persist across the periodic
sync, credit cutoff/restoration, suspension and monitor restart. Attempting to change
a portal key to `access=monitor` is rejected. Ordinary owner and monitoring keys remain
file-owned. Direct edits to a portal key's file line are overwritten by database sync.

On the first start with this version, the database adds a `keys.models` JSON column
in place. All older portal keys migrate to all-model access, intentionally replacing
the previous implicit primary-only restriction (and any temporary file-only edits).
Existing tokens stay valid: no key regeneration is needed. Back up the billing SQLite
database and key file, then restart **only the monitor** with the same billing config,
database and key file. Its initial reconciliation repairs existing funded, approved
users' keys automatically; Gufo reloads the file without an inference-server restart.
Apply any desired explicit restrictions afterwards through Admin **Keys**.


#### Editing prices

Signed in as admin, the **Pricing** tab (also on the monitor page and in the profile
menu) edits the table: one row for **Default** and one per model, in US dollars per 1M
tokens (up to 6 decimals, converted exactly to micro-USD), next to the cost of an
example request of 1000 prompt tokens, 200 of them cached, and 100 output tokens.
**Add model** offers the models Gufo reports; Default cannot be removed. **Save** checks
the table and replaces the prices file atomically (a temporary file in the same
directory, synced, then renamed over it, keeping the file's mode). The new prices apply
to requests billed from then on, without a restart; charges already in the ledger never
change. **Revert** drops unsaved edits.

Scripts use the same API with the admin token: `GET /api/admin/pricing` returns
`{"default": {...}, "models": {...}, "served_models": [...]}`; `PUT /api/admin/pricing`
with `{"default": {...}, "models": {...}}` replaces the whole table and returns it.
Prices are integers from 0 to 10^12 micro-USD per 1M tokens with exactly the fields
`input`, `cached_input` and `output`; `default` is required; at most 64 models, named
with 1 to 128 characters, without surrounding spaces or control characters. An invalid
table gets `400` with a message and changes nothing.

The file follows the same rules, except that it may omit `default`. The monitor reads
it at start only: after editing it by hand, restart the monitor. A save from the admin
page before that restart overwrites the hand edits with the table the page shows.

### Metering and key sync

- Portal keys are named `u<account>-<n>` in Gufo's key file; only those are billed and
  only those are ever added or removed. Other keys, such as yours and the monitor's,
  are left alone. The file stores SHA-256 digests only; a new key's token is shown to
  its owner once.
- Each completed request becomes one `usage` ledger row, unique on its request id and
  log time, and lines older than the newest billed line are skipped, so re-reading the
  log after a restart never bills twice. A request already running when the balance
  runs out still completes, so a balance can end slightly negative.
- The key file holds a portal key exactly when its account is approved and its balance
  is positive. It is updated after every change that can flip this (a debit that empties
  the balance, a deposit, a credit, approval, suspension, key creation or deletion) and
  checked every minute. Gufo applies the file within about a second.
- Pending deposits are re-checked every 30 seconds for up to a day, then rejected.

### Usage (admin only)

The **Usage** tab on the portal, the monitor's Usage section, and **Admin: usage** in
the profile menu compare internal usage with portal users' usage. Choose 7, 30 or 90
UTC calendar days, including today. Cards show each group's cost, the internal share
of combined cost, and prompt-plus-output tokens (cached tokens are part of the prompt,
not added twice). Tables show internal usage by key and both groups' costs by UTC day.

**Internal usage is not charged.** Requests with a named non-portal key, such as
`owner` or a hand-made key, are valued at the current prices when metered. That cost
is saved permanently: later price changes do not reprice old requests. These requests
never use credits, alter balances, write ledger rows or remove keys. Requests without
a key name are skipped. Gufo's monitoring polls are already excluded from request logs.

SQLite gains one `usage_log` table automatically (`CREATE TABLE IF NOT EXISTS`),
shared by internal requests (`kind=internal`, no user) and portal requests (`kind=user`,
with a user id). Each row stores the timestamp, key name, unique
`request@timestamp` reference, model, prompt/cached/output counts and cost in micro-USD.
For users, the row is written in the same transaction as the ledger debit; free requests
are also recorded. Replayed references cannot add another row. No existing columns
or ledger rows change. Users' reported money always comes from usage ledger debits,
not from recomputing prices. Earlier debits without a usage row still count toward
cost and requests, but their token counts are unknown: the UI explicitly notes them
and token totals include only known counts. No tokens are inferred from ledger text.

`GET /api/admin/usage?days=N` requires admin authentication (a portal session is not
enough). `days` defaults to 30 and must be an integer from 1 through 365; invalid
values return 400 with a message. The response has `internal` (`totals`, `by_key`,
`by_day`) and `users` (`totals`, `by_day`). Aggregate fields are `requests`, `prompt`,
`cached`, `generated`, `cost_micro`; user aggregates additionally carry
`tokens_unknown_requests`. Keys use `key`, days use `day` (`YYYY-MM-DD`, UTC).

### Deposit audit (admin only)

Each credited deposit records the receiving wallet's USDC balance right before and
right after it, so the books can be checked against the chain later:

- **Solana:** from the deposit transaction itself, the `preTokenBalances` and
  `postTokenBalances` entries of `receiver_token_account` (USDC mint only) at the
  configured commitment, plus its `slot` and `blockTime`. Exact for that transaction.
  When the transaction created the account (no pre entry, a USDC post entry with the
  receiver as owner), "before" is 0 and the note says `account created by this deposit`.
- **Base:** USDC `balanceOf(receiver)` at blocks N-1 and N, N being the receipt's block
  (stored as `slot`), plus the block's timestamp. Block granularity: other transfers to
  the receiver in block N show in the delta. Many public nodes serve no historic state;
  their errors leave the values empty (never estimated).
- **At credit:** the receiver's balance read live when crediting
  (`getTokenAccountBalance` / `balanceOf` at `latest`) and its time; for reference only,
  as later transfers move it. A failed read leaves it empty and never delays a credit.
- **Delta check:** when both balances are known and after minus before differs from the
  credited amount (several transfers in one transaction or block, fees), the deposit is
  still credited by the usual rules and gets an `audit_note` such as
  `balance delta 1.00 != credited 0.99`.

The `deposits` table gains the columns `receiver_before_micro`, `receiver_after_micro`,
`slot`, `block_time`, `receiver_live_micro`, `live_at` and `audit_note` in place at
startup (`ALTER TABLE ... ADD COLUMN`, once); deposits credited before have them empty.
They are written in the credit's transaction and never change afterwards.

**Receiver identity.** Each credit also stores the receiver it was verified against,
taken from the checker that verified it, never from later config: `receiver_owner`
(Solana wallet / Base address), `receiver_account` (Solana token account / Base address)
and `asset` (USDC mint / contract). Re-verification checks each deposit against its own
stored receiver, using only today's RPC settings (URL, commitment, confirmations). So when
you switch receiver wallets, old deposits stay verifiable against the old receiver and new
deposits use the new one. Deposits credited before identities were stored have them
empty (`identity: "config-fallback"`): they are re-verified against the receiver
configured now, which is wrong for them after a switch; the pane marks them `config`.
These three columns are added in place at startup the same way as the audit columns.

The **Deposits** tab on the portal, the monitor's Deposits section and **Admin:
deposits** in the profile menu list them, newest first, with a **Download CSV** link and
a **Re-verify against chain** button. Routes (admin authentication, like the others):

- `GET /api/admin/deposits?limit=N` (1 to 1000, default 200): `deposits` rows with `id`,
  `t` (credit time), `user_id`, `email`, `chain`, `tx`, `sender`, `amount_micro`,
  `receiver_before_micro`, `receiver_after_micro`, `receiver_live_micro`, `live_at`,
  `slot`, `block_time`, `audit_note`, `receiver_owner`, `receiver_account`, `asset`,
  `identity` (`stored` or `config-fallback`) and `explorer` (Solscan or Basescan URL), and
  `totals` (`credited_micro`, `deposits`) over all credited deposits.
- `GET /api/admin/deposits.csv`: every credited deposit as CSV (UTC ISO times). Text
  starting with `=`, `+`, `-`, `@`, tab or carriage return gets a leading `'` so a
  spreadsheet does not run it as a formula.
- `GET /api/admin/deposits/verify?limit=N` (1 to 50, default 50): fetches the newest
  credited deposits from the chain again, one at a time, 0.25 s apart, and compares
  sender, amount, balances, slot and block time with what is stored. Each result is
  `ok`, `mismatch` (with `problems`), `unavailable` (RPC failure, chain disabled) or
  `skipped` (the run stops checking after 3 RPC failures in a row); `notes` list values
  only one side has, such as balances a Base node no longer serves. Each result carries
  its `identity` status. One run at a time
  (409 `busy` otherwise). It never changes credits or stored values.

### Operations

- **Verify** marks the email verified exactly like the link (status
  `pending_verification` becomes `pending_approval`); the link stops working. It fails
  with `already_verified` for a verified address.
- **Approve** credits `signup_grant_micro` once per account, however often it is
  pressed. Only email-verified accounts can be approved.
- **Reject** and **suspend** take the account's keys out of Gufo's file; **unsuspend**
  restores them if the balance is positive.
- **Credit** adds or removes (negative amount) micro-USD with a note: refunds,
  corrections, gifts.
- **Ledger:** every balance change is a row in the append-only `ledger` table (triggers
  refuse updates and deletes), written in the same transaction as the balance. To audit
  an account: `sqlite3 billing.sqlite "SELECT * FROM ledger WHERE user_id=1"`.
- **Backups:** the database uses WAL; back it up with
  `sqlite3 billing.sqlite ".backup backup.sqlite"` while the monitor runs.
- **Deposits sent from an unlinked wallet** are rejected with `sender_not_linked`. The
  user can link that wallet and submit the transaction again; a credited transaction
  can never be credited again.

### Portal security

- **Admin data:** the account list holds emails and verification links; like the rest
  of the monitor, reading it takes the admin sign-in.
- **Verification tokens** are stored in the database as issued, because the admin page
  must show the link; they are cleared once used. Anyone with the database or the admin
  token can verify an account, which still needs the admin's approval.
- **Passwords:** scrypt (N=2^14, r=8, p=1) with a per-account salt; at least 10
  characters. Login and signup are limited to 10 attempts per minute per client
  address. When the connection comes from loopback (a tunnel or proxy on this host),
  the client is `CF-Connecting-IP`, else the last `X-Forwarded-For` entry; any other
  peer is keyed by its own address, whatever headers it sends. Signing up with a
  registered email answers like a new sign-up.
- **Sessions:** a random 32-byte id in the `gufo_portal` cookie (`HttpOnly`,
  `SameSite=Strict`, 30 days, `Secure` with `--secure-cookie` or behind a proxy sending
  `X-Forwarded-Proto: https`); the database stores only its SHA-256.
- **CSRF:** every POST and DELETE needs the `X-Gufo-Portal: 1` header and a JSON body,
  which a cross-site page cannot send without a CORS preflight the portal never grants.
- **Wallets:** linking signs a single-use message (domain, address, chain, random nonce,
  issue time; valid 10 minutes) with the wallet: Ed25519 for Solana, EIP-191
  `personal_sign` for Base. A wallet belongs to one account, and deposits count only
  when the sender is a wallet linked to the depositing account.
- **Responses** carry the monitor's CSP and headers; the portal loads nothing from
  other hosts, and wallets are reached through the browser extensions only.

## Security

- **Gufo API key:** it stays in the monitor process. It never appears in a response,
  the page or the monitor's own log.
- **Routes:** `/`, `/static/*`, `/api/portal/*`, `POST /api/admin/login`,
  `POST /api/admin/logout` and `GET /api/admin/session` are public. `/monitor` and
  every other `/api/` route (`/api/state`, `/api/stream`, `/api/stats/long`, `/api/keys`,
  `/api/admin/accounts`, ...) are the admin's alone, whoever connects and from where,
  this host included: a portal session is not enough. Without the admin sign-in, API
  routes answer `401` and `/monitor` redirects to `/`.
- **Admin token:** on a public URL it is the key to the kingdom: it reads every
  account's email, approves and credits accounts, creates and revokes Gufo keys and
  opens the monitor. Keep the generated 43-character random token (or another long
  random one) and never share it. Scripts send it as `X-Admin-Token` or
  `Authorization: Bearer`. It is compared in constant time; a wrong token at sign-in
  costs half a second, and sign-in is limited to 10 attempts per minute per client
  address, counted like the portal's (`CF-Connecting-IP` from loopback). Changes are
  JSON requests, so a cross-site form cannot submit them.
- **Admin cookie:** `gufo_monitor_admin` holds its expiry time and an HMAC of it under
  the admin token; the monitor refuses it after 12 hours (30 days when signed in with
  `"remember": true`, so ticking **Keep me signed in**; it cannot be revoked short of
  changing the admin token), and an open
  event stream ends then too. It has `Path=/` (sent to `/monitor` and `/api/`),
  `HttpOnly` and `SameSite=Strict`, and `Secure` with `--secure-cookie` or behind a
  proxy that sends `X-Forwarded-Proto: https`. Signing out clears it in the browser;
  to invalidate every issued cookie at once, change the admin token and restart.
- **Response headers:** a strict CSP (`default-src 'self'`, no inline script,
  `frame-ancestors 'none'`), plus `nosniff` and `no-referrer`.
- **Gufo itself:** the monitor changes Gufo only through the keys file: with the admin
  token, or, with `--billing-config`, for portal keys as balances and accounts change.
  Every other route is read-only.

To reach the pages from elsewhere, put the listener behind a TLS reverse proxy or tunnel
([Cloudflare tunnel](#cloudflare-tunnel)); the portal is then public and `/monitor`
stays behind the admin sign-in. Keep Gufo's own port private unless you route its API.

## Tests

```sh
node tests/tools/monitor_icons_test.js
node tests/tools/monitor_auth_test.js
python3 tests/tools/monitor_test.py
python3 tests/tools/gateway_test.py
python3 tests/tools/billing_test.py
python3 tests/tools/billing_chain_test.py
python3 tests/tools/library_test.py
node tests/tools/librarytools_test.js
node tests/tools/markdown_test.js
node tests/tools/talk_test.js
```

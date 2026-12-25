# MCP server and agent model

Shuttle's MCP server runs **inside the browser** (C++, `chrome/browser/shuttle/`, so upstream merges rarely touch it).
MCP manages agents, sessions and tabs and offers page tools; CDP stays the transport underneath and an escape hatch.
Many agents share one Shuttle instance. Smoke tests: `scripts/smoke-mcp.mjs`, `smoke-session-cdp.mjs`,
`smoke-agents-page.mjs`, `smoke-network.mjs`.

## Model

| Term | Meaning | Chromium mechanism |
| --- | --- | --- |
| **Agent** | Identity (id = kebab slug `^[a-z0-9]+(-[a-z0-9]+)*$`, ≤64; name, color, optional avatar) + its own persistent storage (cookies, logins, local storage). Created/updated/deleted over MCP or `chrome://agents`. | One persistent, non-default `StoragePartition` per agent (`StoragePartitionConfig::Create(profile, "shuttle-<id>", "", false)`) inside the single Chrome profile; list persisted in the pref `shuttle.profiles` (partition dirs are hashed and can't be listed back). |
| **Throwaway agent** | `create-agent { throwaway: true, idleMinutes? }`: generated id `tmp-<12 hex>`, name/color as usual, no avatar, no `persistSessionCookies`. Deleted with its tabs and save-text files after `idleMinutes` (1-1440, default 15) without activity (MCP calls, CDP messages, a running call, a person looking at a tab; with no session the clock runs from the last session's end). At most 50 live (`--shuttle-max-throwaway-agents`, 0 = off). `state-save`/`state-load` refused. Shown on `chrome://agents` with a "Temporary" chip; `list-agents` adds `throwaway`, `idleMinutes`, `expiresAt`. | In-memory `StoragePartition` (`StoragePartitionConfig::Create(profile, "shuttle-tmp-<id>", "", true)`), registry entry in memory only: nothing survives a restart. Deletion empties the partition (`ClearData`; Chromium never unloads it). Chromium still writes the partition's GPU shader caches to `Storage/ext/shuttle-tmp-<id>/def/`; they go with the agent and at startup. Ids are never reused in a run (a reused id would find the old in-memory partition). Plan: `plans/THROWAWAY-AGENTS.md`. |
| **Session** | One MCP client working as one agent. | In memory only (agents re-open after a restart; session restore isn't relied on). |
| **Tab** | Leased to exactly one session. | `WebContents` created with `SiteInstance::CreateForFixedStoragePartition`; lease data in `AgentTabLease` (`WebContentsUserData`). |
| **Tab group** | The agent's visible identity: one group per agent (all its sessions' tabs), label = name, color = agent color, avatar on the chip. | Upstream tab groups, user-facing strings renamed to "agent"; C++ `TabGroup` ids unchanged for cheap merges. |

- One Chrome profile only; profile-wide state (content settings, history, downloads, extensions) is shared. Accepted.
- Several sessions may share an agent: shared storage (last writer wins), exclusive tab leases.
- No incognito anywhere, CDP included: `Target.createBrowserContext` fails by design.
- Groups exist only as agents: manual group creation (menus, shortcuts, history "open in group") is a no-op; restored
  tabs come back ungrouped. Renaming/recoloring a group writes back to the agent.
- Tab menu "Hand tab to agent ▸" / dragging a tab into an agent's group = adopt (reopened in the agent's storage,
  leased to its latest session); "Take back from agent" reopens it in the user's storage. Dragging out leaves it
  leased but ungrouped (known gap).
- No startup window: Shuttle starts windowless unless it has URLs; the first agent tab or the user creates a window.
  Linux: a person starting it (tty/desktop) gets `chrome://agents`; it keeps running windowless while a session is open.

## Endpoint and protocol

- Same port as CDP (9222, or a free port; see `DevToolsActivePort`), path `/mcp`. Hook in
  `content/browser/devtools/devtools_http_handler.cc` → `DevToolsManagerDelegate::HandleMcpRequest` →
  `ChromeDevToolsManagerDelegate` → `shuttle::ShuttleService` (KeyedService on the default profile).
- JSON-RPC 2.0 over POST, plain `application/json` responses (net::HttpServer sends whole responses: no SSE), stateless
  (no `Mcp-Session-Id`). GET → 405; notifications → 202. Requests with an `Origin` not in `--remote-allow-origins` are
  rejected (web pages can't call `/mcp`); the Host check is upstream's `RequestIsSafeToServe`.
- Default: localhost only, no auth (same trust as the CDP port). Network mode (`--shuttle-listen`, `network_access.cc`)
  requires a token for remote clients; plain HTTP.
- Service pieces: `mcp_tools` (tool table + schemas), `profile_registry` (agents ↔ partitions), `session_manager`
  (sessions, groups, leases, capture handles, viewports), `session_cdp_filter`, `page_tools` + `agent_browser_sidecar`,
  `avatar_cache`.

## Agent tabs

- `allocate-tab`: background tab in the profile's normal window (created if none), in the agent's group.
- **Unthrottled while leased:** the lease holds `IncrementCapturerCount(stay_hidden=false, stay_awake=true)`, so
  background agent tabs report `visible`, run rAF at full rate and don't throttle timers.
- **Viewport:** applied as an emulation override owned by the lease (`Emulation.setDeviceMetricsOverride` through an
  internal DevTools client), so it survives activation and works below Chrome's 500 px window minimum.
- **Opened tabs stay in the partition:** popups, `noopener`/`target=_blank` and Cmd/middle-click tabs from a leased tab
  (upstream leaks the last two to the default partition; patched in `WebContentsImpl::CreateNewWindow` and
  `browser_navigator.cc`). They join the same session and group. CDP-triggered popups need `userGesture: true`.
- **Blank tabs stay in the partition:** a tab allocated without `url`, and `about:blank` along the way, stay in the
  agent's storage (upstream gives a site-less SiteInstance the default partition; patched in `SiteInstanceImpl`,
  fork commit 50). Probe: `scripts/smoke-isolation.mjs`.
- **No external apps:** links to external apps (`mailto:`, `atomicbi://`, ...) in agent tabs are dropped silently:
  no "Open app?" prompt (it blocked the tab's clicks), no error page (fork commit 52). Normal tabs keep Chrome's prompt.
- **Session cookies persist:** an agent's session cookies (no Expires/Max-Age) survive a browser restart, like
  Chrome's main partition with "Continue where you left off" (upstream drops them in every non-default partition).
  Per-agent opt-out: `persistSessionCookies: false` on `create-agent`/`update-agent` (`list-agents` shows it;
  toggle in the `chrome://agents` edit dialog), stored as `persist_session_cookies` in the agent's `shuttle.profiles`
  entry (missing = on). A partition's network context is configured once, so a change applies at the next start;
  opting out deletes nothing (the cookie store drops the agent's session cookies at its next load). Hook:
  `shuttle::ShouldPersistSessionCookies` (`agent_partition.cc`), called from `ProfileNetworkContextService`; it
  maps the partition path (`Storage/ext/shuttle-<id>/def`) back to the agent.
- **Cookie flush** (`FlushCookieStore`) on close-session, agent deletion and `OnClosingAllBrowsers`: cookies set right
  before `Browser.close` were otherwise lost in every partition.
- Deleting an agent closes its tabs, flushes, then `AsyncObliterateStoragePartition` (a still-loaded partition is
  wiped at the next launch).

## Per-session CDP endpoint

`open-session` returns `cdpEndpoint = ws://127.0.0.1:<port>/devtools/session/<sessionId>`: a browser-level DevTools
connection filtered to the session (content hook `DevToolsManagerDelegate::CreateConnectionFilter`;
`session_cdp_filter.cc`). Playwright `connectOverCDP(cdpEndpoint)` and `agent-browser --cdp` see only the agent's world:

- `Target.getTargets`/discovery/auto-attach: only the session's tabs; attach/close/activate on foreign targets → error.
- `Target.createTarget` → a leased tab; `Browser.close` → close-session (never quits the browser).
- Browser contexts/cookies (`Storage.*`) map to the agent's partition.
- Page endpoints (`/devtools/page/<id>`) can't reach other targets. The browser-wide endpoint stays open for tooling
  and DevTools; agents are told to use their session endpoint.
- Gotchas: internal commands sent from inside an agent-host event must be posted (re-entrant detach crashed
  `TargetHandler::AutoAttach`); a DevTools client's `GetTypeForMetrics()` must be DevTools/Extension/RemoteDebugger/Other;
  a client that auto-attached with `waitForDebuggerOnStart` holds new navigations until it disconnects (upstream).

## Session lifetime

- **Tabs a CDP connection creates close with it.** `Target.createTarget` / Playwright `newPage()` on a session
  endpoint makes a session tab that closes when that connection ends (`SessionCdpFilter` remembers them). Tabs from
  `allocate-tab`, tabs handed to the agent and popups stay with the session. Use `allocate-tab` for a tab that must
  outlive the connection; a new connection always lists the session's tabs (Playwright `pages()`).
- **Idle timeout:** a session closes (tabs, cookie flush, sidecar) after `idleTimeoutMinutes` without activity:
  default 0 = never (2026-11-24: sessions no longer time out unless asked; `--shuttle-session-idle-timeout=<minutes>`, 0 = off; `<n>s` for probes), per session on
  `open-session`, changed later with `update-session` (0 = never, e.g. before a long sign-in by a person).
  Activity = MCP calls naming the session or one of its tabs, client messages on its CDP connections, and a person
  switching to one of its tabs (or looking at it when the timeout hits; never in `--headless`, where windows are
  "active" with no one looking). An MCP tool call still running (e.g. a long `wait-for`) counts until it answers.
  A connected but silent client doesn't count, nor does one waiting on a single long CDP command: send something
  (any command) more often than the timeout, or set `idleTimeoutMinutes` 0.
  Sessions the browser opens for the user (`chrome://agents` "Open tab", a tab newly handed to an agent) have no
  timeout; an existing session keeps its own.
- **Automatic and session closes discard the tabs** (no `beforeunload` dialog, no unload handlers), so no tab outlives
  its session or connection. `release-tab` still closes ordinarily.
- **An expired session doesn't close its CDP sockets.** A client on the session endpoint sees its targets detach and
  be destroyed (if it subscribed); its socket stays open until it disconnects, `createTarget` then fails (unknown
  session), and a reconnect to the old endpoint is refused.
- **`open-session` warns** (`warning`, `openSessions`) when the agent already has open sessions; the new one still
  opens. `list-sessions` shows `lastActivityAt` and `idleTimeoutMinutes`.
- Probe: `scripts/smoke-tab-guards.mjs` (own launch in `smoke-all.sh`, idle timeout 8 s).

## Page tools (agent-browser sidecar)

[agent-browser](https://github.com/vercel-labs/agent-browser) (Rust, Apache-2.0, bundled unmodified with LICENSE +
NOTICE) supplies the page tools, proxied through `/mcp`.

- `tools/list` = the agent/session/tab tools + curated page tools (`snapshot click fill upload-file type press select check
  uncheck scroll wait-for eval get-text screenshot back forward reload console errors state-save state-load hover
  dblclick find open`), ~7.6 KB of schema instead of agent-browser's 63 KB `core` set. Kebab-case names; every page
  tool takes a required `targetId` (the session is derived from the tab). `wait-for` merges the five `wait_*` tools.
  `upload-file` is handled in C++ (see "Files and downloads"); the sidecar's own `upload` tool is only called after the
  browser staged the files. Hidden: tabs, close, profile/auth/launch, `path`/`extraArgs`; agent-browser's own
  download/upload path arguments are never passed through.
- Definitions: `config/agent-browser-tools.json` → `scripts/gen-page-tools.mjs` → `page_tools_data.inc` (C++ raw
  string; regenerate and commit together). Args are whitelisted against each tool's schema; unknown args are an error.
  Results drop agent-browser's `structuredContent`/`lifecycle` envelope (`click` → `{"clicked":"@e3"}`, no data → `ok`).
- `screenshot` (fork 60, issue #27): agent-browser captures in device px with no scale option, so the browser
  rescales. Default `scale: "css"` (divide by the tab's device scale factor; the viewport emulation keeps the native
  factor), optional `maxSize` (longer edge), default JPEG (quality 80, like `capture-tab`). When a rescale is needed it
  asks the sidecar for PNG, decodes it (Rust PNG decoder) on the thread pool, resizes (`RESIZE_BETTER`) and encodes
  once; otherwise it passes `format`/`quality` through untouched. The browser names the capture file itself (random
  `shot-*` in the session's `shots` dir, passed as `path`) and reads it fd-anchored (private dirs, no links, regular
  file; 48 MiB cap for a rescale, 10 MiB returned as is), then deletes it (best effort: a capture written after a timeout, or one skipped at
  shutdown, stays in the shots dir until a retired-session sweep exists): agent-browser leaves images over 10 MiB out
  of its reply but still reports success, so the reply's image is never used, and a success always carries an image.
  At most 4 screenshots run at once across sessions (else "Busy ... retry"); captures are read and rescaled on one
  sequence (one decode at a time). Probe: `smoke-page-tools.mjs` (own 2x launch in smoke-all).
- `PageToolManager` keeps one `Sidecar` per session (`agent-browser mcp --tools all`, env `AGENT_BROWSER_CDP=<session
  endpoint>`, constant `AGENT_BROWSER_SESSION=s`, `AGENT_BROWSER_NAMESPACE` unset, private per-session
  `AGENT_BROWSER_SOCKET_DIR=<tmp>/acab-<16 hex of SHA-256(session id)>`: the daemon socket `<dir>/s.sock` is the temp dir
  + 29 bytes and must stay <= 100 bytes (Mac `sun_path` 104); a longer `TMPDIR` (> 71 bytes) moves the dir to `/tmp`.
  `scripts/check-sidecar-socket-path.mjs` models and checks the lengths). Calls are
  serialized per sidecar; a `tab_switch {tab:<targetId>}` precedes calls for a different tab. Never set
  `AGENT_BROWSER_PIN_TAB` (a fresh daemon opens a stray tab).
- Each sidecar starts a daemon that outlives the MCP process: on session close send the `close` tool (3 s), then
  kill; `AGENT_BROWSER_IDLE_TIMEOUT_MS` is the fallback. Per-job timeout 60 s (wait + 15 s; 20 s cold start), then the
  process is killed and restarted on the next call. Cold first call ~0.5 s, later calls 25-50 ms.
- Binary: `$SHUTTLE_AGENT_BROWSER`, else `Contents/Helpers/agent-browser` (Mac) or next to the executable (Linux).
  `scripts/fetch-agent-browser.sh <Helpers-dir>` installs the pinned version; `release-mac.sh` signs it with the app.
- Later, data-driven: port the hot-path tools (snapshot, click, fill, press, wait-for, eval) to in-browser C++ with the
  same names, refs and output; the sidecar keeps the long tail.

## Files and downloads

Per-agent private file workspace plus upload through the sidecar and download through Chromium's download pipeline
(Plan 2/2). `get-capabilities` adds `fileTools: {version: 1, upload, download, transfer}` (`capabilitiesVersion` stays
1): `true` when the components are compiled in; upload also needs the agent-browser sidecar at runtime. Errors use the
same envelope as other tools (`isError: true`, `structuredContent.error: {code, message}`, text JSON) with codes
`invalid_path`, `file_not_found`, `file_too_large`, `workspace_full`, `origin_mismatch`, `not_multiple`,
`unknown_download`, `unsupported`.

- **Workspace.** `<profile>/shuttle/files/<agent>/{in,out}` (directories 0700, files 0600; nested directories 0700),
  removed when the agent is deleted (and its storage/profile) or with the profile. Paths are relative to `in/` or
  `out/`; absolute paths, `..`, `.`, empty segments, backslashes, control characters, invalid UTF-8 and overlong
  names/paths are refused (`invalid_path`), while Unicode names are accepted. Each segment is opened with `openat`
  + `O_NOFOLLOW`, then `fstat` must show a private regular file owned by the user with one link (`st_nlink == 1`,
  not group/world writable); symlinks, hard links and non-private files are refused or omitted from listings. All disk
  I/O runs off the UI thread (`ProfileRegistry`'s file sequence). Limits: 2 GiB per file, 10 GiB per agent, 512 KiB per
  MCP chunk, 64 files per upload.
- **`put-file {agent, path, data, offset?, final?}`.** Base64 chunk (at most 512 KiB decoded) written at `offset`
  (contiguous chunks) under `in/...`; `final: true` publishes it atomically (`linkat` + unlink) and never overwrites
  an existing file. Returns `{path, size, final}`. Partial files live under reserved hidden temp names and are not
  listed.
- **`read-file {agent, path, offset?, length?}`.** Reads at most 512 KiB (default `length` 512 KiB, max 512 KiB; larger
  is `file_too_large`) from `in/` or `out/`. Returns `{path, offset, length, size, eof, data}` (base64; `length` is
  the bytes returned).
- **`list-files {agent, path?}`.** Sorted `{files:[{path, size}]}` for `in/` and `out/` (or under `path`); regular
  private files only (links omitted; missing file is `file_not_found`).
- **`delete-file {agent, path}`.** Deletes one private regular file (symlinks, hard links and directories are
  `invalid_path`); returns `{path, deleted: true}`.
- **`upload-file {targetId, selector, files[], expectedOrigin?}`** (page tool, main frame only; mutating, so blocked
  while a CAPTCHA on the tab is solving/executing/verifying). `files` are workspace paths under `in/` (non-empty, at
  most 64). One file works with a CSS selector or `@ref`; several files need a CSS selector and an input with the
  `multiple` attribute, checked in the page's isolated world (otherwise `not_multiple`, never silently truncated; a
  `@ref` with several files is `unsupported`). `expectedOrigin` must be an http/https origin matching the tab's main
  frame (`origin_mismatch` checked before staging, after staging and after attach; a page that read the files before
  a late mismatch cannot be undone). The browser copies the files from the opened workspace descriptors into
  `<profile>/shuttle/staging/<session_id>/<call>/<i>/<basename>` (private 0700/0600), so later edits or replacement
  of the workspace file do not change the staged copy; the sidecar then calls `agent_browser_upload` with the staging
  paths. Staging paths are scrubbed from every result and error; success returns `{attached: true, files:[{name,
  size}]}`. The session's staging directory is deleted on session close (and shutdown). `get-capabilities.fileTools.
  upload` reflects the compiled component; a missing sidecar returns an error.
- **`download-url {targetId, url}`.** http/https only (anything else `unsupported`); uses
  `DownloadRequestUtils::CreateDownloadForWebContentsMainFrame` with `set_prompt(false)` and
  `DownloadManager::DownloadUrl`, so the download uses the leased tab's cookies, proxy and storage partition, with no
  save dialog. Returns `{started, targetId, url}`.
- **Downloads.** `DownloadRegistry` observes the profile's `DownloadManager` for every Profile: at creation
  (`IN_PROGRESS` only, so history loaded after a restart is not restored) it captures the owner from the original
  `WebContents` (session, agent, tab). Downloads with an unknown owner are never listed. `downloadId` is the download
  GUID. `list-downloads {agent, targetId?}` returns `{downloads:[{downloadId, agent, targetId, sessionId, url, state,
  filename, path, receivedBytes, totalBytes}]}` (downloads triggered by clicks, `<a download>`, blob URLs, POST and
  `target=_blank` tabs are included); `get-download` and `cancel-download {agent, downloadId}` answer
  `unknown_download` for an unknown id or another agent's download. States: `pending`, `in_progress`, `complete`,
  `interrupted`, `cancelled`, `blocked`. Closing a session cancels its in-progress downloads; finished files remain
  visible through `list-files` after a restart.
- **Target routing and safety.** The hook lives inside `DownloadTargetDeterminer::DoGenerateTargetPath` (via the
  delegate's `GetShuttleDownloadDirectory`), not by pre-setting a path in `DetermineDownloadTarget`: when the agent
  owns the download and the path is not forced, the virtual path is set to
  `<profile>/shuttle/files/<agent>/out/<SanitizeDownloadFilename(suggested)>` with `UNIQUIFY`, `confirmation_reason_
  = NONE`, extensions not notified and `create_target_directory_ = false`. The path is not forced and no confirmation
  is requested, so danger, insecure-download and URL checks still run and dangerous types (e.g. `.exe`) stay
  `blocked`; there is no bypass tool. `ChromeDownloadManagerDelegate::ReserveVirtualPath` creates the `out/`
  directory (0700, no links) on a blocking thread pool task and reserves through `DownloadPathReservationTracker`;
  any failure returns `SAME_AS_SOURCE` with an empty path (interrupted with `FILE_SAME_AS_SOURCE`, never a prompt or
  fallback to the user's Downloads folder). `DownloadPrefs` is never modified. Agent downloads are never auto-opened
  (`ShouldAutomaticallyOpenFile`, `ShouldAutomaticallyOpenFileByPolicy` and `SetOpenWhenComplete(false)`). Download
  files are created 0600 by `base::File`/`ReplaceFileWithPermissions`; Chromium still writes its own intermediate
  files in `out/`.
- **Scoped CDP.** On session connections, `DOM.setFileInputFiles` is allowed only with a list of string paths
  strictly inside that session's staging directory (an empty list is allowed); malformed `Input.dispatchDragEvent`
  data or drag `files` outside the staging directory are denied. `Browser.setDownloadBehavior` is not relaxed (the
  sensitive-command rule in `scope_auth.cc` still requires the session's own `browserContextId` in isolated
  profiles); the tools never call `Browser.setDownloadBehavior`.
- **Probes.** `smoke-files.mjs` (own fresh-profile launch in `smoke-all.sh`; phase 1 then a restart on the same
  profile for phase 2): workspace round trips and errors, upload types/empty/large/Unicode/multiple/non-multiple/
  origin/staging immutability/path scrubbing, symlink/hard link/traversal refusals, scoped CDP denials, downloads
  (direct, duplicate UNIQUIFY, cookie, PDF, Content-Disposition traversal, `<a download>`, blob, POST, new tab,
  concurrent, cancel, server drop, dangerous `.exe` blocked, session close cancel, other-agent scoping) with SHA-256
  comparisons and 0700/0600 checks, then restart persistence/no-history/delete-agent cleanup. Unit tests:
  `file_workspace_unittest.cc` (`unit_tests`). Written; not yet compiled or run.

## `chrome://agents`

Lit WebUI (`chrome/browser/resources/agents`, `chrome/browser/ui/webui/agents`) from cr elements and cr vars only
(Chromium Settings look, no custom brand colors). Lists agents with avatar, sessions and tabs (2 s refresh while
visible); create, edit name/color/avatar (file → center crop 256 px data: URL) and "Keep session cookies after
restart", delete (storage wiped), end session,
focus a tab, "Open tab" (foreground tab in the agent's storage, e.g. to sign in). Calls the MCP tools via
`chrome.send('callTool')` (allowlisted in `build_webui.gni` `legacy_chrome_send_users`).

## Per-agent proxy

Each agent can send its traffic through its own proxy (`docs/FEATURES.md` "Per-agent proxy"; probe `smoke-proxy.mjs`).
A proxy is a string `scheme://[user[:password]@]host:port` (`http`, `https`, `socks5`) or an object
`{scheme, host, port, username?, password?, bypass?: [string]}` (`bypass` in net::ProxyBypassRules syntax; an entry
matching every host is refused). `null` = no proxy (system proxy, as before). Refused: socks4 ("resolves DNS locally;
use socks5") and SOCKS with a username or password ("SOCKS proxy with authentication is not supported").

- `create-agent {…, proxy?}` (also with `throwaway: true`; the throwaway proxy lives in memory only).
- `update-agent {id, proxy?}`: a value sets it, `null` clears it. Applies live: the next request of an open tab uses it.
- `list-agents`: `proxy` is `null`, `{scheme, host, port, username?, hasPassword, bypass?}` or `{unreadable: true}`
  (a stored proxy that can't be read; the agent then fails closed, it never goes direct). The password is never returned.
- `set-proxy-all {proxy, agentIds?}`: copies one proxy into every persistent agent (or the listed ones); `proxy: null`
  clears. Returns `{updated: [agentId]}`. Each agent keeps its own copy; later edits don't touch the others.
- `assign-proxies {proxies: [proxy], agentIds?, reuse?}`: one proxy per agent, in order (default agents: persistent,
  by creation then id). Fewer proxies: the rest stay as they are and are listed in `unchanged`; `reuse: true` cycles
  through the list. More: the extras are listed in `unused`. Any bad entry fails the whole call with an error that names
  `proxies[i]`, and nothing is written. Returns `{assigned: [{agentId, proxy}], unchanged, unused}` (proxies redacted).
- `test-proxy {agentId, url?}`: loads `url` (default `https://api.ipify.org?format=json`) through the agent's own
  network context. Returns `{agentId, ok, latencyMs, status?, body?, proxy?, error?: {code, message, proxyAuthFailed?}}`.
  `proxyAuthFailed` is true after a 407 with the stored password refused. Targets: public http(s) only (loopback,
  localhost, private and link-local IP literals and userinfo URLs are refused; no redirects).
- HTTP/HTTPS proxy auth (407) is answered automatically with the stored credentials, no dialog. A wrong password is
  detected per request; the agent then sends no credentials for 60 s (changing its proxy or running `test-proxy`
  resets this).
- WebRTC: tabs of an agent with a proxy use `disable_non_proxied_udp`, their per-URL WebRTC rules are cleared, and
  prefetch/prerender/preconnect are disabled for them. Every tab of a profile whose own proxy preference names a
  proxy (command line, policy, extension, settings: fixed servers or PAC) gets the same WebRTC policy. No MCP field;
  native Chromium policy only. See `docs/WEBRTC.md` (TURN, UDP and worker limits).

Limits (`docs/FEATURES.md` "Scope and known limits"): covers requests through the agent's own storage partition, not
browser-level traffic or WebRTC in workers. `localhost` and loopback are never proxied (Chromium's implicit bypass). Speculative loading (prefetch, prerender,
preconnect) is disabled by default; an explicit setting or policy can re-enable same-site prefetch outside the proxy.
In-flight requests end when the proxy changes; new ones use the new proxy. The MCP is a trusted local control plane:
the network-mode token is the only authorization.

## Fingerprint persona

A Chromium **profile** has at most one fingerprint persona (`docs/FINGERPRINT.md`; probes
`smoke-fingerprint-persona.mjs`, `smoke-fingerprint-runtime.mjs`), shared by every tab, agent and storage partition of
the profile: it is **not** an agent property, agents have no `fingerprint` field and cannot differ. **Applied at runtime,
profile-wide, from each tab's next navigation:** user agent string, Client Hints (`Sec-CH-UA*`,
`navigator.userAgentData`), `Accept-Language` and `navigator.language(s)`, `navigator.platform`,
`navigator.hardwareConcurrency`, `navigator.deviceMemory`, `screen.*` size and color depth, `window.devicePixelRatio`.
**Time zone and locale** (phase 1, not compiled or run yet): `timezone` and `locale` are applied as the renderer
process' ICU default time zone and locale (V8 notified): `Date`, `getTimezoneOffset`, `Intl.DateTimeFormat`
(`resolvedOptions().timeZone/locale`), `Intl.NumberFormat` and the other `Intl` APIs, `toLocale*String`; they follow in
open tabs at once, with no navigation. ICU's default is process-wide (no per-frame isolation inside a process); other
profiles are kept out only because content never shares a renderer process between profiles (read in the source, not
tested here), and in `--single-process` the two values are not applied at all (see FINGERPRINT.md "Scope"). `timezone` must be a known IANA id
(`set-fingerprint` refuses an unknown one). Pages and dedicated workers of the profile's tab processes are covered;
shared and service workers in their own processes are not guaranteed. A DevTools `Emulation` timezone/locale override
still wins while it is set. **Coherence:** every persona (generated or patched) is checked as one device, so an impossible
combination is refused with a `fingerprint: ...` error and nothing is written (browser version in Chrome's scheme,
platform version, architecture, desktop-only hardware and screen, Apple Silicon minimums, languages against locale, WebGL
against the os and architecture; `docs/FINGERPRINT.md`). **WebGL** (optional `webgl: {vendor, renderer}`, not generated by a preset, `null` clears,
not compiled or run yet): only what `getParameter(UNMASKED_VENDOR_WEBGL / UNMASKED_RENDERER_WEBGL)` returns, in pages and
dedicated workers; no other WebGL value, limit, extension or rendering output changes (`docs/FINGERPRINT.md`).
**WebGPU** (no field; not compiled or run yet): with a persona applied, `navigator.gpu.requestAdapter()` resolves `null`
when the persona's `os` is not the host's or it has a `webgl` override; otherwise the real host adapter is exposed. No
adapter value is ever faked (`docs/FINGERPRINT.md`, WebGPU row).
**Accepted and returned but NOT applied:** the internal seed. Canvas, audio, fonts, media
and WebRTC SDP/stats are not spoofed (WebRTC IP handling is only the native proxy policy above), and workers are
otherwise not supported. A persona set or changed with open tabs applies its user agent, client hints and
`navigator.language(s)` at each tab's next navigation or reload (the page already shown keeps what it loaded with);
`Accept-Language` of the profile's requests follows at once; the user agent of the network contexts themselves follows
at the next browser start (page requests carry the new one already).

- `set-fingerprint {fingerprint}` (required): `null` clears the persona. Otherwise `fingerprint` is `{preset?,
  browserVersion?, locale?, languages?, timezone?, hardwareConcurrency?, deviceMemory?, screen?: {width?, height?,
  devicePixelRatio?, colorDepth?}, webgl?: {vendor, renderer} | null}`; `preset` is `windows-chrome`, `macos-chrome` or `linux-chrome`. With `preset` a new
  persona is generated (the profile keeps its internal seed) and the other fields override it; without `preset` the other
  fields patch the current persona (`locale` moves `languages` with it unless given) and a preset is required when there
  is none. Clearing and setting again draws a new seed. Unknown fields (and `seed`, `userAgent`, `os`, `platform`,
  `clientHints`) are refused, as is any value that doesn't agree with the others and a `timezone` ICU does not know;
  errors start with `fingerprint: ` and
  nothing is written. Returns `{fingerprint}`.
- `get-fingerprint {}`: returns `{fingerprint}` (`list-agents` does not carry it): `null`, the persona `{version, preset, os, platform, browser: {brand, version}, userAgent, clientHints:
  {platform, platformVersion, architecture, bitness, mobile}, locale, languages, timezone, hardwareConcurrency,
  deviceMemory, screen: {width, height, devicePixelRatio, colorDepth}, webgl?: {vendor, renderer}}` (`webgl` only when
  set), or `{unreadable: true}` (a stored value that
  can't be read; see FINGERPRINT.md). The seed is never returned.
- `create-agent` / `update-agent` **refuse** a `fingerprint` argument with an error naming `set-fingerprint`; the earlier
  per-agent form never shipped and is not kept. A persona stored per agent by that draft is ignored and removed.

## CAPTCHA native detection (fork 66, not yet compiled)

The browser detects and solves "puzzle-slide" CAPTCHAs itself, with **no DevTools/CDP** in the path: detection runs
through `RenderFrameHost::ExecuteJavaScriptInIsolatedWorld` (an embedder-range isolated world,
`content::ISOLATED_WORLD_ID_CONTENT_END`), the drag through trusted
`blink::WebInputEvent`s forwarded on the frame's widget host. The wire format is frozen in the shared contract
(`captcha-contract.md`, kept with the Manager); this section is the tool surface. Code: `chrome/browser/shuttle/`
(`captcha_rules`, `captcha_detector`, `captcha_registry`, `captcha_tools`, `captcha_collector`, `captcha_executor`).
Rules are Manager-owned: the browser holds the last applied snapshot in memory only (no disk, no pref), and Manager
policy (`detect-only` vs `auto-solve`, provider, attempts) never reaches the browser.

- **`set-captcha-rules {revision, rules}`**: replaces the whole snapshot atomically. Strict parser: ids
  `^[a-z0-9][a-z0-9-]{0,62}$`, ≤ 32 rules, ≤ 64 KB JSON, hosts exact or `*.` suffixes
  (no scheme/port/path), path prefixes start with `/`, selectors are ≤ 200 chars of pure data (no control characters;
  they reach the page only as JSON string literals inside `querySelector` in `try/catch`, never as code — a rule has
  no JavaScript field anywhere), unknown keys rejected. Invalid → `{ok:false, error:"invalid-rules",
  details:[{ruleId?,error}]}` and the old snapshot stays. A lower revision than applied → `stale-revision` unless the
  revision less than or equal to the applied revision with different content → `stale-revision`. Success:
  `{ok:true, revision, applied}`. Replacing retires challenges whose rule vanished.
- **Rule types and roles (ITEM 3)**: `type: "puzzle-slide"` (the default) keeps `binding:{background, piece, handle,
  track, instruction?}` exactly and **expands** to roles `background`/`piece` (kind `content`) and `handle`/`track`
  (kind `control`), all required, `all:false` — the canonical JSON of the alias is unchanged, so existing snapshots,
  revision idempotence and rule hashes survive the upgrade. `type: "generic"` takes `roles: {<name>: {selector
  (1..512 data chars), required? (default false), kind? "content"|"control" (default content), all? (default false)}}`
  with 1..12 names matching `^[a-z][a-z0-9_-]{0,31}$` and at least one content role; roles and binding never mix.
  The declared kind replaces the old handle/track name check everywhere: a `control` role is geometry-only for
  freshness (its pulsing bytes never make a plan stale) and is excluded from the internal state digest, which covers
  content roles only. `all:true` means the selector is a group: detection requires every match present and painted
  (the key uses the first match plus the count), measurement uses the union box, and the group is captured as that
  union's screenshot. `puzzle-slide` output (images, geometry, freshness) is byte-for-byte unchanged; only the
  internal digest formula drops control roles as specified.
- **Root sanity (ITEM 3)**: evaluated in the detection check and again on every challenge tool call (the capture
  stores the viewport). A `detect.root` that resolves to `html`/`body`/`:root`, or whose rect exceeds 900×900 CSS px
  or 60% of the viewport in either axis, is refused with no input (`root-sanity`): detection never opens a challenge
  for it, a stored capture that fails the re-check is retired, and `solve`/`sample`/`finish`/`reset`/`diagnose`
  answer `root-sanity`. `cancel` still works (it must be able to release), and `get-captcha-challenge` stays a pure
  stored read.
- **`get-captcha-rules {}`**: `{revision, applied, enabledCount, lastError?}`.
- **`probe-captcha {targetId}`**: one detection pass, detect only: `{targetId, frames:[{url, ruleId?,
  state:"none"|"candidate"|"ready"|"excluded", missing?}]}` (hence `root-sanity`/`missing-<role>`/`hidden-<role>` in
  `missing`). The URL gate (rule page/frame hosts and path prefixes)
  runs in the browser; the in-frame check reads root/required/excluded/visibility/image-loaded there.
- **`wait-captcha-events {cursor?, waitMs? 0..30000, default 20000}`**: long-poll of the browser's event ring (256
  kept): `{events:[{seq, at, type: "challenge-ready"|"challenge-gone"|"solve-started"|"solve-finished", challengeId,
  targetId, ruleId, ruleHash, kind:"puzzle-slide"|"generic", outcome?, reason?}], cursor, bootId, dropped?}`. `cursor`
  is the last `seq`
  returned. `bootId` identifies this browser process and remains stable; `dropped` counts events missed for that cursor.
  Events never carry images, solutions or keys.
- **`get-captcha-challenge {challengeId}`**: the captured state of one live challenge: `{challengeId, targetId,
  ruleId, ruleHash, type:"puzzle-slide"|"generic", stateRevision, capturedAt, images:{role:{mime,b64,width,height,
  source}}, instruction|null, geometry:{role:{x,y,width,height}} (CSS px in the frame viewport at capture), frameUrl}`.
  Missing
  and gone challenges are tool errors whose text starts `challenge-not-found: ` or `challenge-gone: `; capturing is
  likewise a tool error. Only this tool returns images; the internal state
  digest never leaves the browser.
- **`solve-captcha-challenge {challengeId, stateRevision, solution:{slideXProportion}, verifyTimeoutMs? (default
  6000), deadlineMs? (default 15000)}`**: rechecks freshness (a changed puzzle picture answers `stale` with **no
  input sent**; the handle/track control affordances animate on their own and are checked by
  selector/presence/visibility/geometry only, never by encoded bytes), computes the contract's travel maths
  (`ratio`: `p·bgW·(trackW−handleW)/(bgW−pieceW)`, clamped; `direct`:
  `p·bgW`), drags handle-centre → centre+travel with 14 eased moves and a 120 ms hold, then evaluates the rule's
  verdict predicates. Returns the `Outcome` (`verified|rejected|stale|expired|unconfirmed|unsupported|error`,
  `acted`, `verified`, `reason`, `timings`, `detail`). The mouse button is always released (finish, cancel, deadline,
  frame or tab death).
- **Verdict predicates (transition semantics)**: the rule's `success` / `failure` markers are compiled to predicates —
  `appear(selector)`, `disappear(selector)`, `textAppears(text)`, `urlChanged`, `urlContains(substring)`,
  `contentChanged(role)` — and the wire keys stay the aliases (`selector` → appear, `text` → textAppears, `url` →
  urlContains) so existing rules parse unchanged. The **baseline** is read just before the gesture's first press
  (for a parked crawl: before the finish swing, i.e. after the sampling). A predicate already satisfied at the
  baseline is **inert** for that attempt and can never produce a verdict; it is counted in `detail` as
  `baseline-true=<n>/<total>`. Failure is still checked before success, the outcome stays three-way, and a spec whose
  predicates are all inert answers `unconfirmed/verify-ambiguous` (never `rejected`); an unreadable baseline answers
  `unconfirmed/verify-baseline-failed`. `contentChanged` compares a bounded element signature (canvas `toDataURL`
  length + a 64-char tail, size-capped; a tainted canvas falls back to its pixel dimensions; `img` to src length and
  natural size; other elements to their innerHTML length). Every Outcome carries `ruleHash` (sha256 of the rule's
  canonical JSON, first 16 lowercase hex chars) next to the challenge's other fields; outcome details carry the page
  ORIGIN only, never the full
  URL.
- **`sample-captcha-trajectory {challengeId, stateRevision, limitPx?, stepPx?, stopProportion?}`**: the measured flow
  for widgets whose piece does not move linearly with the handle (Shopee: 80 px of slider turned a 48×48 piece at
  `translateX 0` into 60×60 at `translateX 81.5`), so no single proportion can land it. Validation and the freshness
  recheck are the solve's (an older revision or a changed capture answers `stale` with **no input sent**); then the
  browser presses the handle centre with trusted input, settles ~150 ms, moves in `stepPx` increments (default 3,
  1..50) up to `limitPx` (default and cap `min(track.width − handle.width, 0.85·background.width)`, 1..1200), waits
  ~20 ms per step and reads the piece after every step: `{challengeId, ruleHash, pressed:true, samples:[{px,
  pieceCenter:{proportionX, proportionY}, rotationDeg}], lastPx, limitPx, stoppedBy:"limit"|"stopProportion"}`
  (proportions relative to the captured background box, rounded to 1e-4; `rotationDeg` is the piece's inline
  `rotate()`, else 0). With `stopProportion` (0..1) the sweep is the vendor's: once a sample's `proportionX` reaches
  the prediction, sampling continues 15 px past that first crossing and then parks (`stoppedBy:"stopProportion"`; 51
  samples instead of 79 on the live widget), instead of sweeping to `limitPx` (`stoppedBy:"limit"`). One session is
  bounded to 1024 samples (`limitPx/stepPx + 1`), so a 1 px step over the full track is one session, not a runaway.
  The button stays **down** — the tab stays locked — and `finish-captcha-crawl` releases it. One session browser-wide
  (a second call answers `busy`); an abandoned press is released after 30 s (outcome `error`, reason
  `crawl-timeout`). A failed per-step read releases at once (`sample-failed`); a plan that would need more than 1024
  samples is refused before any input (`bad-plan`). The event ring keeps its four types: the sampling start is a
  `solve-started` with `reason:"crawl"`, and the finish (or its timeout/cancel) produces the usual `solve-finished`
  with the verdict.
- **`finish-captcha-crawl {challengeId, targetPx?, verifyTimeoutMs? (default 6000), deadlineMs? (default 15000)}`**:
  requires a parked crawl of that challenge, else `no-session`. `targetPx` (the solver's `pixelsFromSliderOrigin`) is
  clamped to `[0, limitPx]`; absent, the release happens where the sampling stopped. Gesture: two swing passes around
  the target with a shrinking amplitude (12 then 6 px), a ~3 px overshoot back to the target, a 900–1600 ms pause,
  then the release at the target — then the same verdict wait as `solve-captcha-challenge` and the same `Outcome`
  (failure checked before success). `timings.totalMs` covers this call; `timings.executeMs` covers press→release, i.e.
  the whole held gesture including the sampling, which is the truthful timing. The session is cleared either way.
- **`reset-captcha-challenge {challengeId, selector, waitMs? (default 8000, 500..15000)}`**: the vendor's first step —
  click the widget's reset control, wait for the picture to change, then capture. `selector` is the reset control's
  CSS (data, like every rule selector: 1..512 chars, no control characters; it reaches the page only as a JSON string
  literal inside `querySelector` in `try/catch`; the vendor uses `#NEW_CAPTCHA svg[viewBox='0 0 16 16']`). The
  challenge's frame is resolved like the other tools; a gone challenge answers `challenge-not-found: <id>` or
  `challenge-gone: <id>`, and a live solve/crawl/capture (or a tab lock, or a running diagnostic) answers `busy` — a
  session is never stolen.
  The element centre is clicked through the same trusted-input path as the drag (offset/zoom mapping, move → press →
  release 60 ms later, **never** a drag; the button is always released). `missing`/`hidden`/`offscreen` controls send
  no input and answer `click-failed: <slug>`. Then the stored background image bytes are polled for up to `waitMs`
  while the **detector** recollects on its own (500 ms/2 s cadence): `{challengeId, ruleHash, clicked:true, changed:
  true|false, waitedMs}`. `changed:true` also when the challenge retired during the wait (the widget re-mounted, so the
  old capture
  is stale by definition). No events, no status/revision change, no collection is started by this tool, and no image,
  hash, selector or URL is returned.
- **`read-captcha-elements {challengeId, selectors[1..8], all?}`**: root-scoped numeric read, no input. Each
  selector is resolved with `root.querySelectorAll` inside the challenge's frame (the rule's `detect.root`, never
  `document`; a match outside the root is simply not returned). `all` enumerates every match, otherwise only match
  `index 0` of each selector. The reply is numbers only: `{challengeId, ruleHash, elements:[{selectorIndex, index,
  count, rect:{x,y,w,h}, angleDeg, visible, canvasHash, imgSrcLen}]}` — `angleDeg` is parsed from the computed
  transform matrix, `canvasHash` is a short bounded canvas signature (largest canvases fall back to their pixel
  dimensions, a tainted canvas too, never its pixels), `imgSrcLen` is the image source length. No text, attributes,
  src or HTML ever crosses the boundary. Gates: challenge live, a stored capture (for the root box), root sanity and
  a live frame; refusals use the existing slugs. At most **10 calls/second per challenge** (`rate-limited`), and the
  call never emits events or changes challenge state.
- **`capture-captcha-elements {challengeId, selectors[1..8], mode? "rendered"|"source"}`**: root-scoped pictures of
  up to 8 matched elements, the only element tool that returns images (like `get-captcha-challenge`). `rendered`
  (default) is `CopyFromSurface` of each element's box; `source` reads the element's own canvas/img bytes, with the
  collector's existing validated-image path (base64 decode + PNG header + 2 MB image guard). Public caps:
  ≤ 8 elements (`too-many-elements`), ≤ 1024×1024 CSS px per element box at DPR ≤ 2 and ≤ 2 MB per PNG, ≤ 8 MB per
  call (`element-too-large`), ≤ 30 calls/minute per challenge (`rate-limited`). Reply: `{challengeId, ruleHash,
  images:[{index, selectorIndex, mime, b64, width, height, source}]}`; an element whose box cannot be captured (hidden
  tab, Viz timeout) or has no source is simply absent. Same liveness/root-sanity gates as the read, no input, no
  events.
- **`run-captcha-gesture {challengeId, anchor, steps[1..300], verify?}`**: plays one trusted-input program through
  the same executor path as the other gestures (no DevTools). `anchor` is a CSS selector inside the challenge root;
  every step coordinate is relative to the anchor's **rect centre** and must fall inside the challenge root expanded
  by 16 px — a point outside refuses the whole program with `outside-root` **before any input** (never clamped).
  Steps: `press`/`move`/`release`/`click{x, y, clickCount?}`, `wait{ms 0..15000}`, `read{selectors[1..8]}`,
  `park`, `key{key: Enter|Tab|Escape|Backspace|Space}`, `type{text: 1..512 printable ASCII}`, and
  `rotate{cx, cy, radius, fromDeg, toDeg, ms 1..15000}` — a press at the point at `fromDeg` around the
  anchor-relative centre `(cx, cy)`, ~16 arc moves to `toDeg` over `ms`, then the release; every arc point must stay
  inside the root + 16 px (`outside-root`). A program ends either with `release` (then the transition-based verdict
  runs; the baseline is read
  immediately before the first press) or with `park` as its last step: the button stays **down**, the tab stays
  locked, and the reply is `{challengeId, ruleHash, parked:true, lastIndex, reads}` where `reads` is the numeric
  `read-captcha-elements` shape of every read step. Caps: ≤ 300 steps counting reads, ≤ 15 s of **active** gesture
  time per stretch (button down and the program running), one active gesture browser-wide (`busy`), ≤ 3 admitted
  attempts per challenge per 10 minutes (`attempt-cap`), plus the usual liveness/root-sanity gates. The caller class
  (`admin` when the request carried a verified admin credential, `scoped` otherwise), rule identity, step count,
  bounding box of the points and outcome go to a VLOG-only audit ring — never images. The `anchor` may be an
  `iframe` element inside the root (cross-origin included): the trusted-input path dispatches at viewport
  coordinates on the challenge frame, so the iframe's own box is the click area (no `elementFromPoint` check).
- **`continue-captcha-gesture {challengeId, steps, verify?}`**: finishes a parked program: the remaining
  `move`/`wait`/`read`/`key`/`type` steps (no `press`/`click`/`rotate`/`park`), ending with `release`. A **fresh**
  verify baseline is read
  immediately before the resume (conditions already true there are inert), then the release and the usual verdict
  wait. The parked press must be continued within 30 s (`gesture-timeout` releases it and unlocks the tab);
  `no-session` without a parked program of that challenge. The resumed stretch gets its own ≤ 15 s active budget.
- **`type-captcha-text {challengeId, selector?, text, submit?}`**: types text into a CAPTCHA input with **real key
  events** through the frame's `RenderWidgetHost` (a `kKeyDown` carrying the character makes blink dispatch keydown +
  keypress + textInput, followed by the keyup; 8..25 ms between characters) — never a synthetic `value` assignment.
  `text` is 1..512 printable ASCII characters (`bad-text` otherwise). With `selector` the element is resolved
  **inside the challenge root** and must be an input/textarea/contenteditable (`bad-target` otherwise) and is clicked
  (trusted) to focus first; without it the challenge frame's focused element is used and `not-focused` is answered
  when that frame is not focused. An optional `submit` selector inside the root is clicked (trusted, same path as the
  reset click) after the last character. Reply `{challengeId, ruleHash, typed:<count>, submitted}` — the text is
  never echoed. Gates: live challenge, root sanity, live frame, tab lock for the duration, one gesture browser-wide,
  the acted-attempt window and ≤ 3 calls/minute per challenge.
- **`fill-captcha-token {challengeId, selector, token, submit?}`**: writes a solver **token** into the page — the one
  place a DOM write is allowed, because a reCAPTCHA/hCaptcha/Turnstile token captcha has no gesture and the token IS
  the answer. A root-scoped isolated-world script sets `input.value` (or `textContent` for any other explicitly
  targeted element) and dispatches `input` and `change` with `bubbles:true` so frameworks notice (same pattern the
  page's own SDK uses); the token is passed as a JSON string literal, bounded to 8..8192 characters with no NUL
  (`bad-token`), root-scoped, and never leaves the page again or appears in any reply. Reply `{challengeId,
  ruleHash, filled:true, submitted}`, optional trusted `submit` click inside the root. Same gates and caps as
  `type-captcha-text`.
- **`discover-captcha-widget {targetId, maxCandidates? 1..8 (default 3)}`**: read-only reconnaissance of a tab that
  has **no rule yet**, so a rule can be written from the result. Runs in the main frame and every live child frame the
  primary page reaches (max 16) and answers
  `{targetId, frames:[{origin, candidates:[{index, selector, box:{x,y,w,h}, score, elements:[{role, selector, tag,
  kind:"img"|"canvas"|"element", box:{x,y,w,h}, cursor?, draggable?}]}]}]}`. Candidates are elements whose id/class
  contains `captcha|verify|slide|slider|puzzle|challenge`, or fixed / absolute (z-index ≥ 100) overlays sized
  150..900 px on both axes that contain a canvas/img or a grab/pointer element; the top `maxCandidates` by
  media + pointer + plausible-size + near-centre score are described (nested duplicates are skipped). Each selector
  is verified to match exactly one element in its frame: a unique `#id`, else `tag.<first unique class>`, else
  `tag.<first class>:nth-of-type(n)`, else `tag:nth-of-type(n)`, else a short ancestor path (≤ 3 levels). Up to 12
  notable descendants per candidate (canvas/img, grab/pointer elements and a wide pointer parent) get a role guess:
  `background` (first big image/canvas near the top or the container centre), `piece` (the next image/canvas
  overlapping it), `handle` (grab/grabbing/pointer cursor, ≥ 20 px tall, in the lower third), `track` (the handle's
  parent when wider than 200 px), else `other`. The reply carries numbers, selectors and short tokens only — never
  text, HTML, `src`, other attributes, or URLs beyond the frame origin. No input, no events, no status change; a tab
  with a live solve/crawl/program or an in-flight discovery answers `busy`, and at most 5 calls/minute per tab are
  admitted (`rate-limited`). `tab-not-found` / `frame-gone` as usual.
- **`cancel-captcha-challenge {challengeId}`**: releases the button (a parked crawl or gesture program included),
  answers the running solve `error/cancelled`, unlocks the tab: `{ok:true, state, ruleHash}`.
- **`diagnose-captcha-recheck {challengeId}`**: metadata-only read of an existing capture through the actual
  `RecheckChallenge` source/screenshot paths (`scroll=false`). Does not collect, solve, send input, change challenge
  status/revision or emit events. The request-time detector hook is skipped. Production recheck stays fail-fast;
  diagnostic mode continues across background, piece, handle and track, returning `roles` keyed by those names:
  `source` (fixed source enum or `none`), `failureStage` (empty on success), `encodedBytesEqual` (bool or null),
  `control` (bool; true for handle/track), `decodedPixelsEqual` (always null), and `geometryDelta` ({x,y,width,height}
  in CSS px or null).
  Fixed stages: `not-captured`, `stored-image-unreadable`, `bad-selector`, `missing`, `hidden`, `moved`,
  `layout-unavailable`, `source-read-failed`, `source-empty`, `source-decode-failed`, `screenshot-read-failed`,
  `encoded-bytes-changed`, `timeout`, `frame-gone`. A role retains its first failing stage even if byte comparison
  also fails; the top-level reason follows the production category precedence. `handle` and `track` are control
  affordances: the knob and rail animate (a pulsing repaint about every 1.3 s on Shopee) and are not puzzle content,
  so they are validated by selector, presence, visibility and geometry only - `encodedBytesEqual` is null for them in
  both production and diagnostic mode instead of a claimed equality. For background/piece, equality is over encoded
  bytes using the existing internal SHA comparison, not visual equivalence. No images, base64, hashes, selectors, URLs,
  page errors or credentials are returned. `decodedPixelsComparison:"not-comparable"` explicitly means no decoded
  comparison was attempted: the bounded probe reuses the encoded recheck rather than adding general image decoding.
  Also returns snapshot `stateRevision`, `ruleHash`, `capturedAtMs`, request `startedAtMs`/`finishedAtMs`,
  completion-time
  `captureAgeMs`, `fresh`, `reason`, and `acted:false`. At most two calls browser-wide, each with the existing 10 s
  recheck deadline and document/tab lifetime guards. Refuses busy/capturing, absent capture, or invalid target/frame.
  Concurrent detector activity may independently replace/retire the snapshot; the diagnostic compares its copied
  capture, not a newly collected one. Run the scoped diagnostic section in `smoke-captcha-detect.mjs` on a fresh
  headless smoke profile: stable canvas/screenshot roles, a pulsing control role that leaves freshness untouched,
  two changed canvas roles, no input and unchanged capture, rule status and event ring. Native build/runtime
  validation is still required on a supported host.
- **Tab lock**: while a challenge is `solving`/`executing`/`verifying`, the mutating page tools (click, dblclick,
  hover, fill, type, press, select, check, uncheck, scroll, open, back, forward, reload, eval, state-load,
  upload-file, and `find`
  when its action is click/fill/check/hover) and session CDP
  `Input.*` / `Page.navigate`/`reload`/`goBack`/`goForward` on that tab answer `captcha-in-progress` (with the state);
  `verifying` is reported as `executing`; reads (`snapshot`, `get-text`, `screenshot`, `console`, `errors`, `wait-for`,
  `find` with action `text`) keep working. A crawl session holds `executing` from the press until the release, so the
  sampling and the finish are covered by the same lock. Released on
  finish, cancel, deadline and tab close.
- **Detection cadence** (documented in `captcha_detector.h`): a debounced pass per load/navigation event plus a
  per-tab timer — 500 ms for 30 s after a candidate (or a load), then 2 s. MutationObserver cannot wake the browser
  without a Mojo channel this feature must not add, and `ExecuteJavaScriptInIsolatedWorld` does not await promises,
  so timers carry the re-checks. `targetId` is the same leased-tab id every other tool and CDP URL uses
  (`SessionManager::TargetIdOf`).
- `challengeId` is opaque (`ch_<hex>`), one per live (tab, frame, widget) instance; an image change re-fires
  `challenge-ready` for the SAME id with `stateRevision` + 1; a solve with an older revision, or a fresh digest that
  differs from the stored one, is `stale` (`acted:false`). A gone widget/frame/tab speaks `challenge-gone`.
- Access class: the CAPTCHA tools are declared `captcha_privileged` on their `mcp_tools.cc` entry, so they require an
  admin in multi-profile mode because the registry is browser-wide (a new CAPTCHA tool must carry the flag to be
  gated); legacy single-profile mode remains unchanged.
- Observation: leased tabs are observed at lease creation and forgotten on lease removal; request-time observation
  remains a fallback.
- Probe: `smoke-captcha-detect.mjs` (fixtures on two local ports; no sidecar, and no CDP is used by the feature
  itself — the probe uses session CDP to prove the tab lock refuses input, mutate the diagnostic canvas fixture,
  and read its input counter).

## Isolated Chromium Profiles (`--shuttle-isolated-profiles`, lane B2, not yet compiled)

Opt-in and off by default. Contract: `PROFILES.md` (frozen; this section only says how the core implements it). Without
the flag nothing below applies: MCP, CDP, the 10-hex session ids and the unauthenticated loopback `/json/*` are as
before. With it:

- **Admin token.** The browser writes a random 256-bit token to `<user-data-dir>/ShuttleManagerAdminToken` (owner-only).
  A caller presents it as the HTTP header `X-Shuttle-Admin-Token` (MCP POST, `/json/*`, WebSocket upgrade). It is checked
  even on loopback, in constant time, and read from **headers only**: never from the URL or `_meta`. The network access
  token (`?token=`) is not an admin credential. Anything else a caller says about its role is ignored.
- **Browser-level tools** (no `_meta` selector allowed, unknown arguments rejected): `get-capabilities` (public),
  `create-browser-profile`, `list-browser-profiles`, `load-browser-profile`, `stop-browser-profile`,
  `delete-browser-profile` (admin only; absent from a non-admin `tools/list`; a non-admin call is `forbidden`).
  `get-capabilities` returns `{capabilitiesVersion, isolatedProfiles:{supported,enabled}, scopedRouting,
  profileScopeMetadata:"shuttle/profileId", bindingVersion, browserEpoch, fileTools:{version,upload,download,
  transfer}}`; `scopedRouting` is true only after the scoped CDP/drain delegates are installed.
- **Scope selector.** `params._meta["shuttle/profileId"] = "bp_<32 hex>"` on any other tool call, parsed before any session
  is touched. Needs admin (`forbidden` otherwise, a selector grants nothing). Malformed (including a non-object `_meta`,
  `null`, a non-string) is `invalid_profile_key`; unknown `profile_not_found`; not ready `profile_not_ready`. No selector:
  the startup Profile captured at startup, never the last-used one. Selector on a browser-level tool: `invalid_profile_key`.
- **Errors.** `isError:true` with `structuredContent.error:{code,message}`; codes as in `PROFILES.md` section 3. Bad
  arguments of the browser tools use `profile_failed` with the fixed message "Unexpected or malformed arguments."; messages
  never contain paths, seeds or tokens.
- **Sessions.** With a router the session id is a browser-wide UUIDv4 (collision-checked in the shared index); the owner
  `{profile, workspace agent, lifecycle epoch, browser epoch}` is recorded and re-derived on every CDP connect. Tab and
  session tools require the tab/session to belong to the Profile the call is scoped to. `open-session` of a Profile that
  is draining answers `profile_not_ready`.
- **Scoped CDP.** The `cdpEndpoint` and each tab `cdpUrl` carry a per-session bearer grant (`?grant=<256-bit>`), random,
  bound to the owner tuple, never the admin token, revoked on `close-session`, idle close, stop or restart. Decisions
  (`ConnectionDecision`): browser socket and browser-global `/json/*` → admin or 403; session socket → unknown or stale
  owner 404, no/forged grant 403, otherwise a **mandatory** scoped filter (admin gets the same filter); page socket → the
  tab's grant or admin. The scoped filter re-checks authorization on every message and closes on revoke; it exposes only
  its own targets (including popups, workers and flattened child sessions), no foreign BrowserContext, no
  `Target.create/disposeBrowserContext`, no browser-level `Storage.*` except the agent's own cookies, no window-bounds,
  command-line or histogram commands, and permission/download commands only with its own `browserContextId`.
  `DOM.setFileInputFiles` and `Input.dispatchDragEvent` file lists are additionally limited to the session's own
  staging directory (see "Files and downloads").
- **Persona.** `set-fingerprint` with a selector (admin) is the only tool that addresses a `stopped` Profile: it does not
  load it, it calls `BrowserProfileRouter::ReplacePersona`, which validates the persona (a FULL persona: `preset`
  required, known time zone; `persona_invalid` otherwise, arguments are exactly `{fingerprint}`), persists the new intent,
  a pending flag and the incremented lifecycle epoch in one registry write, and answers `{fingerprint: <summary, no
  seed>}`. The bootstrap commits it (new seed) at the next load; a Profile still in memory is committed at once. Ready,
  loading, initializing, draining: `profile_busy`; failed: `profile_not_ready`. Clearing is `persona_invalid`. Cookies and
  storage are never touched. Every other tool on a stopped Profile stays `profile_not_ready`.
- **Discovery page.** `/` is gated like `/json/*` (admin or 403) when isolated profiles are on.
- **Drain / stop.** Closes admission, revokes grants, closes sessions and connections, stops the throwaway timer, flushes
  cookies, then polls every 100 ms for up to 2 min until no handle is left; a timeout leaves it `draining` (`drain_timeout`).
- Probes (opt-in, `smoke-all.sh --with profiles`): `smoke-browser-profiles`, `smoke-profile-routing`, `smoke-profile-cdp`,
  `smoke-profile-network`, `smoke-profile-cookies`. Written, never run.

## Open

- `outerWidth/outerHeight` report the window, not the resized tab viewport (detectable mismatch).
- Empty sessions (all tabs closed by hand) stay open until `close-session` or the idle timeout.
- Fidelity mitigations (`Runtime.enable` suppression) and remote takeover/screencast: not in the browser.

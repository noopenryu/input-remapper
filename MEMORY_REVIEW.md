# Memory-usage review — long-running daemon & TUI (`4d63c05`, HEAD)

Focus: steady-state growth over long uptime, leaks, and any input that can
turn a small request into a large allocation ("memory bomb") in
`mouse-remapd` (the only long-running process; the TUI/CLI are secondary).

Method: full read of `src/`; grep audits for `new`/`malloc`/raw owning
pointers, containers, queues and thread spawns; Docker test suite
(`./scripts/docker.sh test release`, 49/49 pass); Docker ASan+UBSan build
with LeakSan (49/49, 905 assertions, **no leak reports**); three runtime
probes compiled in Docker against the release objects (probe source
deleted afterwards, not committed); read-only `/proc` observation of the
host's running daemon. All build/test work happened in Docker per
`AGENTS.md`; the host service was not touched on any run.

> Caveat on the host numbers: the installed host daemon (0.1.0-2) predates
> HEAD — it rejects `mouse-remapd --version`, which HEAD accepts. Its
> allocator/ownership design is the same, so its RSS is a useful baseline,
> not proof for HEAD. No soak test of the HEAD binary was possible:
> Docker isolation (by design) has no `/dev/input` or `/dev/uinput`.

## Bottom line

There is **no classic leak** in the event hot path: the daemon is
single-threaded, RAII-owned, and its per-event state is fixed-size arrays.
Observed predecessor build: **VmRSS 6,416 kB, VmData 520 kB, VmSize 9,300 kB
(peak = size), 1 thread**, after 136,393 s uptime and 1,340,403 processed
events with a 349-byte config — i.e. no growth trend attributable to events.

Two real problems remain, both "bounded input → disproportionate peak,
retained afterwards":

1. **YAML alias amplification in config reload** (probe-confirmed):
   a 900 kB config expands to ~79 MiB peak RSS and ~1.9 s of epoll-loop
   stall, and glibc keeps the freed heap — RSS stays at the new high-water
   mark after the reload is rejected. Caps exist, but are checked only
   *after* the whole config is built.
2. **`pending_retries_` never evicts** (probe-confirmed): one map entry is
   kept forever for every device path that ever failed or was removed.
   Growth is slow and path-number-reuse-limited in practice, but it is
   unbounded by design, and one sub-path re-attempts a (now ineligible)
   device every 100 ms forever.

Everything else found is bounded-by-design or allocator high-water
retention (RSS plateaus at the largest transient, never returns it) —
there is no `MemoryMax`/`MemoryHigh` backstop in the unit and `STATUS`
exposes no memory telemetry, so operators cannot see the plateau happen.

---

## Findings

### M-1 (Medium, probe-confirmed). Config size caps are enforced after parsing — YAML anchors/aliases amplify a ≤1 MiB file to tens of MiB and a multi-second stall

- `src/common/config.cpp:352-358` rejects >1 MiB input and
  `load_config` (`:532-591`) correctly stat-checks regular files and
  re-checks size while reading. But `load_config_from_string` then builds
  the *entire* `AppConfig` — loops at `:426` (devices), `:469`
  (mappings) and `:121-138` (key lists) `push_back` without any count
  check — and only calls `validate_config` at `:526`, after all copies.
- Probe (in Docker, release objects): a 900,107-byte flow-style config
  with one anchored device aliased 300,000 times (`devices: [&d {...},*d,…]`)
  was rejected with "Too many device profiles (max 128)" — after
  **1,893 ms** and a VmHWM jump of **78,764 kB (7,300 → 86,064 kB, ~87×
  amplification)**. The mappings-level variant (900,092 B) cost 1,103 ms
  and a further 28,640 kB peak. The daemon's single epoll thread stalls
  for the full parse; input, IPC and signals queue behind it.
- Reachability: `RELOAD` via IPC (peer must pass `SO_PEERCRED` + `input`
  group checks; reload rate limit is 100 ms, which does not stop a single
  2 s stall) or SIGHUP with a crafted file at the configured path. The
  config file is trusted-ish, so this is a robustness/DoS issue, not a
  remote exploit — but the file is also user-editable, and the *retained*
  RSS is the long-term cost: after rejection, freed chunks stay in glibc
  arenas (`VmData` step-up), so one bad reload permanently raises the
  daemon's footprint until restart.
- Fix: reject on node *size* before iterating — yaml-cpp `size()` on the
  devices/mappings/key-list sequences is known upfront; check
  `> kMaxDevices` / `> kMaxMappingsPerDevice` / `> 8` and fail before any
  per-element copy. That removes the `AppConfig` deep-copy blowup (the
  dominant term). The YAML node graph from `LoadAll` alone is still
  linear in alias count; if that matters, also reject alias nodes
  (the schema needs no anchors). Add a regression test: alias-expanded
  config must fail fast (assert wall-clock/memory, not just the error).

### M-2 (Medium-low, probe + code). `DeviceManager::pending_retries_` grows monotonically; definitive classifications spin at 10 Hz forever

- `src/daemon/device_manager.hpp:131` — `pending_retries_` is an
  `unordered_map<std::string, PendingRetry>`. Entries are erased only on
  a successful grab (`device_manager.cpp:132,336`) or `ungrab_all()`.
  `remove_device()` *adds* an entry (`:369`) for every unplug, and a
  failed timed reopen re-adds it (`schedule_retry`, `:96-114`) with
  backoff capped at 30 s (`retry_delay_ms`, `:90-94`) — never dropped.
- Probe: scheduling 10,000 distinct paths, then running due retries
  against nonexistent devices, left **10,100 entries, none evicted**.
  Per entry (map node + heap string key — `/dev/input/eventNNN` exceeds
  SSO — + 16-byte retry record) the cost is on the order of 10² bytes
  (estimate, not directly measured); 10 k entries ≈ 1–3 MiB, retained
  for process life. In practice the kernel reuses low event numbers, so
  realistic growth is far slower — but distinct paths have no ceiling
  in code.
- Worse sub-case (code-confirmed): in `try_add_device`, the
  virtual-self return (`:308-310`) and the ineligible-device return
  (`:316-320`) neither erase nor reschedule a pre-existing retry entry,
  whose `next_attempt` is already in the past. `retry_due_devices`
  (called every 100 ms epoll tick) then re-opens/re-classifies that
  device **10×/s forever**, with a debug log per attempt. Reachable when
  an event node is reused by a non-keyboard/mouse device (or one of our
  own uinput devices) after having previously failed as a real device.
- Fix: (a) erase the pending entry on definitive outcomes (virtual-self,
  ineligible); (b) bound the map — e.g. drop entries after N attempts
  (udev `add` on replug re-creates them), and/or a hard entry cap with
  oldest-first eviction; (c) expose `pending_retry_count()` (accessor
  already exists, `device_manager.hpp:94`) in `STATUS`.

### M-3 (Low-medium, code). No systemd memory ceiling and no memory telemetry

- `packaging/mouse-remapd.service.in` sets extensive hardening but no
  `MemoryMax=`/`MemoryHigh=`/`MemorySwapMax=`. With M-1-class transients
  and glibc high-water retention, a bad reload can park the daemon at
  ~10² MiB RSS indefinitely; nothing kills or even reports it.
- `DaemonStatus` (`src/daemon/daemon_app.cpp:206-212`, `ipc_protocol`)
  reports paused/uptime/grabbed/events only. Heap/RSS, client count
  (`IpcServer::client_count()` exists) and pending retries are invisible
  to operators and to the TUI.
- Fix: add `MemoryHigh=`/`MemoryMax=` sized from a measured worst-case
  legit parse (start from the observed ~9.3 MB VSZ baseline + headroom;
  validate against a max-size valid config before committing numbers),
  and add `rss_kb` (from `/proc/self/status`, read on `STATUS` only),
  `clients`, `pending_retries` fields to `STATUS`. Consider
  `malloc_trim(0)` after a successful reload if RSS plateau is observed
  in the field — measure first; do not add it blind.

### M-4 (Low, code). TUI undo history is capped by count, not bytes — 50 × full-config snapshots

- `src/tui/tui_model.hpp:83` caps history at 50 entries, each a deep
  `AppConfig` copy (`tui_model.cpp:203-214`); `saved_config_` plus the
  live `config_` plus a transient `candidate` copy in every mutating op
  (`:225,253,287,308`) add ~3 more copies at peak. Total resident
  history ≈ 50 × config size regardless of that size.
- A config parsed from a ≤1 MiB file can hold on the order of 10⁴ rules
  (512/device × 128 devices are the validation caps, `:264-286` of
  config.cpp; file size is the practical limit), i.e. several MiB per
  snapshot and **hundreds of MiB worst-case** for a maxed-out config
  edited in the TUI. Typical configs (host: 1 device, 2 rules) are
  negligible. This is the short-lived TUI, not the daemon.
- Fix if it matters: budget history by estimated bytes (e.g. stop
  pushing snapshots beyond an aggregate cap), or store deltas.

### M-5 (Low, code/SPEC). TUI stream bursts queue unboundedly in FTXUI's `Post` queue; monitor error path bypasses the line cap

- `monitor_lines` is capped at 200 (`tui_app.cpp:1302-1304`), but every
  stream event first does `screen.Post(capture-by-value)` (`:1293`,
  capture at `:562`). The worker thread (`ipc_client.cpp:503-531`)
  posts per line with no backpressure or drop counter; FTXUI's internal
  task queue has no bound we control. Tasks only check
  frozen/generation when they eventually *run*.
- In normal use the producer is human input (EV_KEY only, ≤ ~30 Hz
  autorepeat per held key) and the UI thread drains between frames, so
  growth is negligible. The bomb case needs a flooding/buggy daemon or a
  long UI-thread block (blocking IPC calls on the UI thread carry
  3–5 s deadlines, `ipc_client.cpp:266-324`) — then tasks accumulate at
  flood rate. Bounded ≤64 KiB is only the socket receive buffer
  (`ipc_client.cpp:506`), not the UI queue.
- Related nit: the monitor error handler (`tui_app.cpp:1318`) pushes to
  `monitor_lines` without the 200-line cap (harmless today — errors end
  the stream — but inconsistent).
- Fix: coalesce/drop at the bridge (atomic pending counter; skip `Post`
  above a threshold), and apply the same cap in the error path.

### M-6 (Info). Retained-capacity / high-water effects (not leaks, but they explain "RSS creep")

- `RemapEngine::rules_`/`chord_triggers_` are `clear()`ed, never shrunk
  (`remap_engine.cpp:24-25`); `DeviceManager::current_config_` duplicates
  `DaemonApp::config_` (two full copies retained, `daemon_app.hpp:41` /
  `device_manager.hpp:134`); TUI label vectors and per-client
  `rx_buffer` strings keep their largest capacity after `clear()`/drain.
- `UinputDevice` intentionally retains its libevdev template for the
  passthrough's lifetime (`uinput_device.cpp:118-121`, freed in
  `close_resources`) — a few KiB per device, bounded by device count.
- `OutputBatch` is a fixed 1,024-event array (`event_types.hpp:31-33`,
  ~12 KiB) held on the stack per batch in `DeviceManager` — bounded, but
  worth knowing for stack sizing if call nesting grows.
- Net effect: after any transient peak (M-1 reload, max-size client
  burst), RSS steps up to that peak and stays. This is malloc behaviour,
  not a leak; M-3's telemetry is how you would notice.

---

## Steady-state memory budget (daemon, bounded-by-design items)

| Component | Bound | Where |
|---|---|---|
| Engine per device | fixed arrays over `KEY_MAX+1` (768): lookup 3 KiB + active 3 KiB + refcounts 1.5 KiB + bitset; compiled rules ≤512/device (~12–22 KiB) | `remap_engine.hpp:76-83` |
| Event batch | 1,024 events, stack, reused per `process_fd` call | `event_types.hpp:31`, `device_manager.cpp:532` |
| IPC clients | ≤32 clients × ≤64 KiB rx = ≤2 MiB (+ kernel socket buffers, transient — slow clients are disconnected, no TX queue) | `ipc_server.hpp:34`, `ipc_server.cpp:246,300` |
| Config file | ≤1 MiB file; parsed copies ≈ 2–3× in daemon (app + manager + reload transient) | `config.cpp:22`, `daemon_app.cpp:119-124` |
| Devices | ≤ real `/dev/input/event*` count; per device: evdev+libevdev, engine, passthrough uinput (+ retained template), 3 map entries | `device_manager.cpp:290-346` |
| Retry map | **unbounded** — see M-2 | `device_manager.hpp:131` |
| TUI client rx | ≤64 KiB residual, ≤1 MiB total, ≤4,096 lines per request | `ipc_client.cpp:19-21,223-241` |
| TUI monitor | ≤200 lines (event path) | `tui_app.cpp:1302` |
| TUI history | ≤50 snapshots × config size — see M-4 | `tui_model.hpp:83` |
| `events_processed_` | `uint64_t`, no wrap in practice | `device_manager.hpp:133` |

## Checked and found OK

- **No raw leaks in tests:** ASan+UBSan+LSan build, 49/49 tests clean
  (covers config, engine, IPC server/client streaming, TUI model).
- **RAII ownership:** `EvdevDevice`/`UinputDevice` move-assign closes the
  old handle first, exchanges pointers (`evdev_device.cpp:28-38`,
  `uinput_device.cpp:55-62`); `open()`/create-from-device failure paths
  close the fd / free the template (`evdev_device.cpp:71-75`,
  `uinput_device.cpp:112-116,152-156,191-195`); `IpcServer::start`
  failure paths close the listen fd and restore umask
  (`ipc_server.cpp:136-186`); udev devices are unref'd per event
  (`daemon_app.cpp:278`); `DaemonApp::cleanup()` is `noexcept`-guarded.
- **No allocation escapes in `src/`:** grep for `malloc`/`new`/raw
  owning pointers finds none outside smart pointers/containers; the one
  `std::jthread` release path was probe-tested — join releases the
  callable's captures immediately (hypothesis disproved, no fd/socket
  retention in `StreamSession::stop()`).
- **Hot path is allocation-free when capture/monitor are off:** engine
  state is fixed arrays (`remap_engine.hpp:77-83`); the device-name copy
  in `process_fd` is gated on a consumer existing
  (`device_manager.cpp:530-531`). With capture/monitor *on*, per-event
  `std::format`/`key_name_from_code` strings are allocated and freed per
  event — churn, not growth.
- **All network/file ingress is capped:** config ≤1 MiB with re-check
  during read (TOCTOU-safe, `config.cpp:569-573`); IPC rx ≤64 KiB/client
  (`ipc_server.cpp:300-303`); TUI request ≤1 MiB / 4,096 lines
  (`ipc_client.cpp:223,232`); stream rx ≤64 KiB (`:506`); handshake
  buffer breaks at 4 KiB (`:408`). Broadcasts have no TX queue — a slow
  client is disconnected on EAGAIN (`ipc_server.cpp:282,341-344,386-392`).
- **CaptureRecorder is bounded:** chord ≤6/8 keys, held-set pinned to one
  device (`capture_state.hpp:35,70-85`).

## Not verified

- HEAD binary under real devices / month-long soak (impossible in the
  Docker isolation contract; host numbers are from the older build).
- The split of M-1's 79 MiB between yaml-cpp's node graph and the
  `AppConfig` copies (combined figure measured; fix works either way).
- FTXUI's internal `Post` queue implementation (M-5 is by-design
  reasoning about our posting loop, not a measured FTXUI leak).
- libevdev/libudev/kernel internal buffering (no growth path found in
  our usage: sync-drain on every read, one unref per udev event).

## Suggested fix order

1. **M-1** — size-check YAML sequences before iterating (one-line-class
   change in `load_config_from_string`, plus a fast-fail regression test).
2. **M-2** — erase retry entries on definitive classification; cap or
   expire attempts; add `pending_retry_count()` to `STATUS`.
3. **M-3** — `MemoryMax`/`MemoryHigh` in the unit (measured numbers) and
   RSS/client/retry telemetry in `STATUS` so any future plateau is visible.
4. **M-5/M-4** — drop-coalescing bridge for stream posts; byte-budget or
   delta history if TUI memory ever matters in practice.

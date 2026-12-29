# BeamMP Private Fork — Wire Protocol (`fork-1`, v1.1.6)

Concise specification of the custom protocol extensions and wire formats implemented in this repository. All offsets, sizes, and field names match the actual source code.

## 1. Double-Hop Architecture

```text
BeamNG.drive Lua (Windows)
  ├── MPCoreNetwork.lua  ──TCP 127.0.0.1:4444 (launcherPort)──┐
  └── MPGameNetwork.lua  ──TCP 127.0.0.1:4445 (launcherPort+1)┤
                                                              ▼
                                                     BeamMP-Launcher.exe
                                                              │
                                           TCP + UDP (default Port 30814)
                                                              ▼
                                                       BeamMP-Server
                                                (Ubuntu 24.04 / Windows x64)
```

- **Local hops (`4444` / `4445`):** Length-prefixed TCP frames (`[int32_t LE payload_len][payload_bytes]`).
  - `launcherPort` (default `4444`): control channel (auth state, `'J'` auto-join, mod sync trigger, session lifecycle).
  - `launcherPort + 1` (default `4445`): in-session game proxy (`GlobalHandler.cpp` `SetupListener()`), bound strictly to `127.0.0.1` (not `0.0.0.0`; requires `launcherPort < 65535`).
- **Remote hop (`30814` TCP + UDP):**
  - **TCP:** framed `[int32_t LE payload_len][payload_bytes]` (after the initial 1-byte raw `'C'` handshake byte). Unauthenticated clients are capped at `4096` bytes per TCP header (`TNetwork.cpp`, gated by `TClient::IsAuthenticated()`), and `ABG:` decompression is rejected before authentication. Authenticated clients allow up to `100 MiB` (likewise in Lua `MPNetworkHelpers.receive`, which also buffers 1–3 byte `partial_header` reads and skips `len == 0` frames). TCP writes per client are serialized under `mTCPSendMutex` and sockets are closed in `~TClient()`; outbound Lua TCP writes queue partial tails in a bounded outbox (`4 MiB`).
  - **UDP:** unframed datagrams (server receive buffer `2048` bytes in `TNetwork::UDPRcvFromClient`). Used for `'Zb'` telemetry, `'u'` unreliable events (`<= 1200` B), and ping `'p'`. `ABG:` decompression in `GlobalParser` runs only for UDP packets (avoiding double decompression on TCP).
  - **Clean shutdown (`v1.1.1`–`v1.1.2`, Windows/POSIX):** console `exit` and OS signals go through cross-platform `RequestGracefulShutdown()` / `ProcessPendingSignals()` so shutdown runs on the main loop instead of inside signal/console handlers. `TNetwork` cancels/closes `mTCPAcceptor` and `mUDPSock` (under `mUDPSendMutex`), joins `mTCPThread`/`mUDPThread` (guarding against self-join), and waits up to `3s` for active `Identify` threads. In `v1.1.2`, `BufferedBackend` moves thread state to a `shared_ptr`, exposes lock-free `request_stop()`, polls `stdin` (`poll()` on POSIX, `PeekNamedPipe` on Windows) before `std::getline`, and safely wakes/waits/detaches on destruction (`CancelSynchronousIo` on Windows) so shutdown never hangs when piped `stdin` remains open.

### Launcher -> Server Routing (`GlobalHandler.cpp`)

`ServerSend(Data, Rel)` sends over TCP (`Rel = true`) for `N`, `W`, `Y`, `V`, `E`, `C`, `t` (when length > 3), for `O`/`T` (acknowledged / large), for `'u'` when length > `1200` bytes, and for non-`'u'`/non-`'Z'` packets when `compressBound(size) > 1024`. Warnings are logged if `'Z'` exceeds `1400` bytes.

---

## 2. `fork-1` Auth Handshake, Version Check & Rate Limit

Server CMake embeds `SERVER_RELEASE_TAG` (default `"v1.1.6"`) and `FORK_PROTOCOL_VERSION` (`"fork-1"`) via `server/cmake/ReleaseTag.h.in` -> `generated/ReleaseTag.h`. `--version` prints:

```text
BeamMP-Server v3.9.4 (<SERVER_RELEASE_TAG>, proto fork-1)
```

TCP framing is unchanged (`[int32_t LE payload_len][payload_bytes]`) after step 1.

1. **C -> S (raw 1 B):** `'C'` (`0x43`).
2. **C -> S (framed):** `"VC" + <client_version>`. Server requires length > 3 B, prefix `"VC"`, and version >= `ClientMinimumVersion()` (`2.7.0`). On failure: `"KOutdated version, launcher version >=2.7.0 required to join!"`.
3. **Per-IP Auth Rate Limit (server):** Normalized IP (IPv4-mapped IPv6 converted to IPv4). Checked **before** reading `"VC"` as well as on password failures. Policy: `5` failed attempts within a `60s` window trigger a `60s` cooldown (bounded map of `4096` entries, pruned/evicted). If locked out, server replies `"KToo many failed authentication attempts. Try again in <N>s."` and closes without sending a challenge.
4. **S -> C (framed challenge):** `'A'` followed immediately by a JSON object (always sent, even when no password is set):
   ```json
   A{"nonce":"<64 lowercase hex chars>","proto":"fork-1","pw":true}
   ```
   - `proto`: exact string `"fork-1"`.
   - `nonce`: 32 random bytes from OpenSSL `RAND_bytes`, lowercase ASCII hex (`[0-9a-f]{64}`).
   - `pw`: JSON boolean (`true` if `General.Password` is non-empty, `false` if empty).
   - Launcher validates `Res.size() >= 2 && Res[0] == 'A'`, parses `Res.substr(1)` as JSON, and requires `proto == "fork-1"`, 64-char lowercase hex `nonce`, and boolean `pw`.
5. **C -> S (framed response, max `256` B):** JSON object (plaintext password `"p"` is **never** sent):
   ```json
   {"h":"<64 lowercase hex OR empty>","proto":"fork-1","u":"<nickname>"}
   ```
   - `proto`: exact string `"fork-1"`.
   - `u`: nickname (trimmed ASCII whitespace, `1..32` B, rejects `< 0x20`, `0x7F`, `:`, `,`, `;`).
   - `h`:
     - If `pw: true`: lowercase hex of `SHA256(nonce + ":" + password)` (`nonce` = exact 64 ASCII hex chars from step 4, `:` = `0x3A`, `password` = raw UTF-8 bytes, untrimmed).
     - If `pw: false`: `""` (empty string).
   - Reference test vector:
     `SHA256("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef:secret")`
     = `"d7503a5eb6aecdaa0ff245b2d13ce5693c0e9a3e64d46f5fd6b10bee681d01c1"`.
6. **Server verification:**
   - Missing/wrong `proto` -> `"KProtocol version mismatch: server requires fork-1 (please update your launcher)."` (does **not** increment the failure limiter).
   - Invalid `u` -> `"KInvalid nickname!"`.
   - Empty `General.Password` -> password check passes regardless of `h`.
   - Non-empty `General.Password` -> `h` must be 64 lowercase hex chars matching the expected digest via constant-time `CRYPTO_memcmp`. Mismatch records a failure and replies either `"KToo many failed authentication attempts. Try again in 60s."` (if cooldown triggered) or `"KInvalid server password!"`. Success resets the IP limiter entry and sets `TClient::IsAuthenticated()` to `true`.
   - All error responses are framed as `'K' + <message>` (launcher displays `Res.substr(1)`).
7. **S -> C (framed):** `"P" + std::to_string(ClientID)`.

---

## 3. `'Zb'` 84-Byte Binary Vehicle Telemetry (UDP)

Defined identically in `server/include/BinaryPosPacket.h` and `client/lua/ge/extensions/positionGE.lua` (`#pragma pack(push, 1)`, little-endian, `sizeof == 84`). Client outbound telemetry uses `'Zb'` unconditionally (legacy `'Zp'` fallback is still accepted on the server for compatibility). Outbound rate is controlled by `positionSyncHz` (default `60` Hz, clamped to `20..100` Hz in `MPUpdatesGE.lua`). Server rejects non-finite `'Zb'` fields and caps per-client position/sequence tracking maps (existing car or `<= 64` entries), zeroing `kind`/`generation` and setting `ownerId = 0xFFFF` when no server meta is set.

| Offset | Size | Type | Field | Notes |
| --- | --- | --- | --- | --- |
| `0..1` | 2 | `char[2]` | `code` | `'Z'`, `'b'` |
| `2..3` | 2 | `uint16_t` | `pid` | Player ID (server checks `pid == client->GetID()`) |
| `4..5` | 2 | `uint16_t` | `vid` | Vehicle ID |
| `6..7` | 2 | `uint16_t` | `ownerId` | Logical owner ID (`0xFFFF` = same as `pid`); server overwrites if `MP.SetVehicleMeta` was set |
| `8..15` | 8 | `double` | `sendMs` | Sender server-synced time (ms) when `clockSynced`, else local time (ms) |
| `16..19` | 4 | `uint32_t` | `seq` | Monotonic per-vehicle sequence number |
| `20` | 1 | `uint8_t` | `kind` | `0` = player, `1` = traffic, `2` = prop |
| `21` | 1 | `uint8_t` | `generation` | Ownership/spawn generation |
| `22` | 1 | `uint8_t` | `flags` | Bitmask (see below) |
| `23` | 1 | `uint8_t` | `simSpeedQ` | `simSpeed * 100` (`100` = `1.0`, clamped `1..255`) |
| `24..35` | 12 | `float[3]` | `pos` | World position (m) |
| `36..47` | 12 | `float[3]` | `vel` | Linear velocity (m/s) |
| `48..63` | 16 | `float[4]` | `rot` | Orientation quaternion `[x, y, z, w]` |
| `64..75` | 12 | `float[3]` | `rvel` | Angular velocity (rad/s) |
| `76..77` | 2 | `int16_t` | `steerQ` | Steering `[-1..1] * 32767` |
| `78` | 1 | `uint8_t` | `throttleQ` | Throttle `[0..1] * 255` |
| `79` | 1 | `uint8_t` | `brakeQ` | Brake `[0..1] * 255` |
| `80` | 1 | `uint8_t` | `clutchQ` | Clutch `[0..1] * 255` |
| `81` | 1 | `uint8_t` | `reserved` | `0` |
| `82..83` | 2 | `uint16_t` | `senderRttMs` | Sender's latest RTT estimate in ms |

### `flags` Bitmask (Byte `22`)

| Bit | Mask | Meaning | Applied on receiver |
| --- | --- | --- | --- |
| 0 | `0x01` | `teleport` (sent for 2 frames after spawn/meta change) | Bypasses jitter buffer & forces reset/teleport |
| 1 | `0x02` | `clockSynced` | Enables direct server-time prediction in `positionVE.lua` |
| 2 | `0x04` | `brakeLight` (`brakelights > 0.5` or `brake > 0.05`) | Applied directly via `MPElectricsVE.applyUdpLights` |
| 3 | `0x08` | `sigL` (`signal_left_input > 0.5`) | Populated on send; turn signals stay synced via TCP |
| 4 | `0x10` | `sigR` (`signal_right_input > 0.5`) | Populated on send; turn signals stay synced via TCP |
| 5 | `0x20` | `lowbeam` (`lights_state == 1`) | Populated on send; headlights stay synced via TCP |
| 6 | `0x40` | `highbeam` (`lights_state >= 2`) | Populated on send; headlights stay synced via TCP |
| 7 | `0x80` | `handbrake` (`parkingbrake > 0.5`) | Applied via `MPInputsVE.applyUdpInputs` (`parkingbrake`) |

Because `'Zb'` is unconditional, `MPInputsVE.lua` always omits `steering`/`throttle`/`brake`/`parkingbrake`/`clutch` (`s/t/b/p/c`) from reliable TCP `'Vi'` updates because they ride inline in `'Zb'`.

### 8-Slot Adaptive Jitter Buffer (`positionGE.lua`)

- Inbound `'Zb'` packets track RFC-style transit jitter (`jitterMs += (|Δtransit| - jitterMs) / 16`, capped Δ < `500` ms).
- `targetBufMs = clamp(jitterMs * 1.5, 0, 45)`.
- If `targetBufMs <= 1.5` ms (or on `teleport` / `generation` change / stream reset), packets deliver immediately to `positionVE.lua` with `playoutDelayMs = 0`.
- Otherwise, packets enter an **8-slot ring buffer** (`st.ring`) and drain in `onPreRender` once `(nowMs() - arrMs) >= targetBufMs`, delivering only the freshest due snapshot to the single-slot mailbox with `playoutServerMs = getServerTimeMs() - targetBufMs` so jitter-buffer wait does not inflate `directPredict`. When full (`count >= 8`), the oldest slot is flushed immediately instead of being dropped.
- `positionVE.lua` normalizes inbound quaternions, computes `acc`/`racc` from unscaled raw velocities (zeroing on first packet / discontinuities), clamps prediction to `[-0.10, 0.18]` s (`maxPredictBack` / `maxPredictAhead`), damps the quadratic acceleration term by `1 / (1 + |rvel| * 1.5)`, uses a `0.35s` `packetTimeout`, and runs a time-based reset settle (`0.12s` forced reset teleport, soft-correction gate `timeSinceReset >= 0.12 and framesSinceReset >= 2`). `MPVehicleGE.lua` throttles server reset events with a `0.05s` window and triggers `positionGE.markTeleport` on local resets and `positionGE.clearVehicle` on destruction.

---

## 4. `'t'` NTP Clock Sync (TCP, `11 -> 17` B)

Sent over TCP every `0.25s` for the first 5 samples, then at `1 Hz` (`positionGE.lua`). Server rejects `'t'` over UDP or with length != `11` (`TServer.cpp`).

- **C -> S (11 B):**
  - Byte `0`: `'t'` (`0x74`)
  - Bytes `1..8`: `uint64_t` `clientMs` (monotonic local ms)
  - Bytes `9..10`: `uint16_t` `selfPing` (client's latest RTT ms; server stores via `SetSelfPing`)
- **S -> C (17 B):**
  - Byte `0`: `'t'` (`0x74`)
  - Bytes `1..8`: `uint64_t` `clientMs` (echoed)
  - Bytes `9..16`: `uint64_t` `serverMs` (`GetServerTimeMS()`)
  - Client strips byte `0`, reads `16` B (`2 × uint64_t`), keeps an `8`-sample minimum-RTT window, rejects RTT `< 0` or `> 5000` ms, and computes `offset = serverMs + rtt * 0.5 - recvMs`. Smooths offset with factor `0.25` (or snaps if unsynced or `|Δoffset| > 150` ms).

---

## 5. `'u'` Unreliable Plugin Events (UDP with TCP Fallback)

- Wire format: `u:<EventName>:<Data>` (same parser as `'E'` via `TServer::HandleEvent` and `MPGameNetwork.lua` `handleEvents`).
- Client Lua API: `TriggerServerEventUnreliable(name, data)` (`MPGameNetwork.lua`).
- Server Lua API: `MP.TriggerClientEventUnreliable(playerId, eventName, data)` (`server/src/LuaAPI.cpp`).
- Transport threshold: packets with total size `<= 1200` bytes go over **UDP**; packets `> 1200` bytes automatically fall back to **TCP**. Server UDP receive buffer is `2048` bytes.
- Server also exposes `MP.SetVehicleMeta(pid, vid, kind, ownerId, generation)` (`"player"`|`0`, `"traffic"`|`1`, `"prop"`|`2`) and `MP.GetVehicleMeta(pid, vid)` to stamp authoritative metadata onto relayed `'Zb'` packets.

---

## 6. `'J'` Auto-Join Trigger (Launcher -> Game Control Channel)

Sent over the local control TCP channel (`launcherPort`, default `4444`) from `launcher/src/Network/Core.cpp` to `client/lua/ge/extensions/MPCoreNetwork.lua`:

```json
J{"ip":"<host_or_ip>","port":30814}
```

- On receipt, `promptAutoJoin` stores `pendingAutoJoin = { ip, port }` and waits `1.0s` on cold boot (`0.1s` if already in a session) so UI/levels finish initializing before connecting once `loggedIn` is true.
- If the payload is not a JSON object with `ip` and `port`, it falls back to `UI.promptAutoJoinConfirmation(params)`.

---

## 7. `mods.json` — 0-MB External Mod Manifest

Generated by `tools/gen_manifest.py` and placed at `<server>/Resources/Client/mods.json`. Allows the server to advertise large `.zip` mods without storing them on disk.

```json
{
    "example_map.zip": {
        "external": true,
        "protected": true,
        "filesize": 123456789,
        "hash": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        "lastwrite": 0
    }
}
```

Server validation (`IsValidExternalManifestEntry` in `server/src/TResourceManager.cpp`):
- Entry must be a JSON object with `"external": true` or `"protected": true`.
- Key must be a plain filename (no `/`, `\`, traversal, or control characters `< 0x20`/`0x7F`) ending in `.zip` (case-insensitive `.zip`/`.ZIP`).
- `"hash"` must be a 64-character hexadecimal SHA-256 string (lowercased on load).
- `"filesize"` must be a positive unsigned integer (`> 0`).
- Invalid entries without a backing file on disk are pruned from `mods.json`.
- **Atomic config & manifest writes:** `mods.json` is written atomically via `.tmp` + rename/replace in `tools/gen_manifest.py`, server `RefreshFiles()` / `SetProtected()`, and launcher `UpdateModUsage()`; `ServerConfig.toml` (`FlushToFile()`), `Launcher.cfg` (`ConfigSave()`), and `mods/db.json` (`EnableMP()`) follow the same atomic `.tmp` + rename pattern (launcher reads JSON files in binary mode).

### Mod Download (`SendFile`), Launcher Validation & Updater Hardening

- Server `SendFile` requires the requested filename to exist in `mResourceManager.GetMods()` (case-insensitive match on Windows, exact on Linux) and **rejects** missing or `protected == true` entries (blocking `mods.json` download and Windows case-sensitivity bypass).
- Before sending, the server verifies `fs::is_regular_file` and that `fs::weakly_canonical(fullPath)` stays strictly inside `fs::weakly_canonical(clientDir)` (blocking symlinks and path traversal). Windows `SendFileToClient` uses a `1 MiB` chunk split; Linux disconnects cleanly if `open()` fails after sending `"AG"`.
- When sending the mod list to clients, the server emits `{ file_name, file_size, hash_algorithm: "sha256", hash, protected: true }`. On the launcher (`launcher/src/Network/Resources.cpp`), `ParseModInfosFromPacket` validates JSON types, `file_size > 0` (`<= 2 GiB` for auto-downloaded mods; unlimited for `protected: true` external mods), 64-char hex `hash`, case-insensitive `.zip` (rejecting `beammp.zip`), and plain filenames. Protected mods are verified locally in `CachingDirectory` (`./Resources` by default) by SHA-256 (1 MiB read buffer); if missing or mismatched, the launcher reports the exact filename, folder path, and expected `sha256` prefix (`8` hex chars). Already-matching files in `mods/multiplayer/` are skipped without overwriting. Auto-downloaded mods write to `.tmp` and rename atomically on completion.
- **Launcher updater transport, integrity & rollback (`v1.1.6`):** `HTTP::Get` enforces HTTPS-only URLs and redirects (`CURLOPT_MAXREDIRS = 5`), validates `CURLINFO_EFFECTIVE_URL` stays on trusted GitHub hosts, caps responses at `64 MiB`, and wraps `thread_local CURL*` in RAII. Releases publish `SHA256SUMS.txt`, and both `RunPrivateUpdateDownload()` and `EnsureClientModZip()` verify SHA-256 digests when present. During swap, `BeamMP.zip` is backed up to `BeamMP.zip.bak` and restored (or deleted if newly created) if replacing `BeamMP-Launcher.exe` fails, `URelaunch()` exits cleanly via `ExitProcess(0)`, and Connect/Bookmark buttons are disabled while downloading.
- **Single-exe client mod bootstrap (`v1.1.3`–`v1.1.6`):** If `BeamMP.zip` is missing next to `BeamMP-Launcher.exe`, `EnsureClientModZip()` downloads it from `https://github.com/<UpdateRepo>/releases/download/<LAUNCHER_RELEASE_TAG>/BeamMP.zip` (falling back once to `releases/latest/download/BeamMP.zip`), validates `PK` header, size (`> 100` B), and `SHA256SUMS.txt`, writes atomically via `BeamMP.zip.boot.tmp` under `gClientZipMutex -> gUpdateSwapMutex`, and installs atomically into `mods/multiplayer/BeamMP.zip` before launching BeamNG. `UUl()` only surfaces `'K'` kick/auth/mod errors in the launcher UI (not in-session `'E'` plugin events). Server UDP `"ABG:"` decompression is capped at `64 KiB`, and launcher UDP reception validates `FromServer == ToServer` and allowed UDP opcodes.

# Install-location flip — sender↔receiver contract

Goal: make "Install to PS5 internal drive" / "Install to PS5 M.2" actually land the game on the
chosen drive. Today the sender only stages the pkg on that drive; it never flips the PS5's
install-location registry key, so the game installs to whatever the system default is. **That is the
bug.** The Windows sender can't write the PS5 registry, so the flip is yours (receiver + install-helper).

Sender Ultra 0.46 now transmits the target with the install op. Your side does the flip.

## 1. Capability advertisement (so the sender never breaks older receivers)

The sender only names a target when the receiver says it can flip. **Add the literal token `iloc1` to
the OP_STATUS status line** (an extra `;`-separated segment is fine — the sender's lane parser skips any
segment with no colon, so `; iloc1` won't disturb RTL/AX/NCM parsing).

- Token present  → sender appends `\t<target>` to `dopen` and `finst` (see §2).
- Token absent   → sender sends the old form (no target), exactly as today. Keep accepting that form.

(The sender keys on this token, not a version number, because the receiver app's version numbering has
run ahead of what the sender tracks — a token can't collide with a non-flip build.)

## 2. The signal (what the sender sends when `iloc1` is advertised)

`<target>` is the literal string `internal` or `m2`.

- **Stream install (default for PS5 FIH pkgs):** `dopen <internalPath>\t<target>`
  (also the `darm`→background-`dopen` path — same `dopen` argument). `llink` and `darm` are unchanged.
- **Standard / fast install:** `finst <source>\t<target>`

The sender does **not** parse the Title ID and does **not** send a separate toggle payload. It only
names the drive. Everything below is yours.

## 3. What the receiver must do (at the START of the dopen / finst handler, before BGFT/DbgInstall)

ShellCore/BGFT reads the live key fresh at install time (FUN_0030dd20 → 0x02880200 / 0x02880300), so the
flip must complete before the install sets up — i.e. first thing in the handler, before you open app.pkg
(stream) or call Sony's installer (finst).

1. **Title ID from the pkg you already have** (param.sfo TITLE_ID preferred; Content ID fallback).
   - `PPSA…` → PS5 → key `0x02880300`
   - `CUSA…` → PS4 → key `0x02880200`
   - any other prefix, or undeterminable → **refuse** (don't guess); abort the install.
2. **If target == m2: confirm an M.2 drive is present before any write of 2.** Absent → refuse (no flip,
   no install). The sender's free-space pre-check is best-effort only and does **not** reliably catch an
   absent M.2, so this guard is authoritative and must live here.
3. `sceRegMgrGetInt(key, &cur)`. Target value: `internal` → 1, `m2` → 2.
   - `cur == target` → skip the flip ("already set").
   - else `sceRegMgrSetInt(key, target)`, then `sceRegMgrGetInt(key)` and verify readback == target.
     rc != 0 or readback mismatch → **fail, abort the install** (don't install to the wrong drive).
4. Only ever write **1 or 2** to **those two keys**. Never `0x02070000` (dead for mid-session flips —
   SetInt rc=0 but readback always 0). Never any other key.
5. Proceed with the normal install.

Confirmed working 2026-12-08: `0x02880200` baseline 1 → `SetInt(…,2)` rc=0 → readback 2. Use the
libSceRegMgr.sprx **stub .so** (dlsym fails for libSceRegMgr on PS5 — do not use dlsym).

## 4. install-helper (v8 → v9)

install-helper is the privileged sidecar that already does the elevated calls the PPSA99999 title can't.
Add a command for the flip and call it from playgo_fill.c's dopen/finst path:

- `set_install_loc <ps4|ps5>\t<internal|m2>` — GetInt the matching key, M.2-present check if m2,
  SetInt+readback-verify, report before/after. (Or expose lower-level `regmgr_get <keyhex>` /
  `regmgr_set <keyhex> <val>` and keep the policy in playgo_fill.c — your call.)
- Link it against the libSceRegMgr stub .so.

## 5. Reporting back (so the sender can show the user the summary)

Put a human line through the channel the sender already reads:
- finst path → a message line in `/data/prospero-win/fast-install.txt` (the sender logs line 2 of it).
- stream path → the stream status/log the sender already surfaces.

Suggested text the sender will just echo: `install location: PS5 was internal, flipped to M.2` /
`install location: already M.2`. On refusal, a clear reason (`no M.2 drive installed`,
`cannot determine PS4/PS5 from pkg`, `install-location flip failed (readback mismatch)`) so the sender
aborts with that message.

## 6. Notes

- The flip is persistent and system-wide (guide §10). Flip-back after install is **out of scope** for
  this version unless requested.
- Nothing else in this code path: no other writes, keys, or patches.

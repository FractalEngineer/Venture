# Meta entitlement check (launch gate)

How Venture answers a game's ownership check, and where each part lives.
Line references are approximate and may drift; function names are the stable
anchor.

## Summary

- The gate belongs to the **game**, not to Venture. A Quest title that uses the
  Meta Platform SDK calls `ovr_Entitlement_GetIsViewerEntitled` and decides for
  itself what to do with the answer.
- Venture is the **platform provider**: it registers that call, forwards it to
  Meta, and returns the real result for the signed-in account.
- Ownership is decided **by Meta's servers**, live, using the account's access
  token. There is no local flag, cache, or config value that grants ownership.
- The launcher does **not** block starting an installed game on ownership
  grounds. It enforces ownership when **adding and installing** a title. The
  runtime answers the game's own check at launch.
- The check is per-game: some titles never ask, some ask once at startup, and
  some poll. `library.cpp`'s `needed_meta_sign_in()` exists precisely because
  behavior varies by title.

## End-to-end flow

```
launcher                                  runtime (child process)
--------                                  ------------------------
1. pick owning account
   Core::owner_for / game_owners
                |
2. build CredentialBroker
   prepare() loads vault creds
                |
3. spawn runtime --account <key>  ----->  main.cpp validates account_key
                                            |
                                         4. make_runtime_session()
                                            brokered provider (launcher pipe)
                                            or OwnedLibrary (CLI fallback)
                                            |
game calls ovr_Entitlement_GetIsViewerEntitled
                                            |
                                         5. entitlement_handler ->
                                            Provider::entitlement()
                                            |
                                         6. live GraphQL query to Meta
                                            with account access token
                                            |
                                         7. Result{} success OR
                                            ErrorCode::not_entitled /
                                            unauthenticated
                                            |
                                         8. delivered to guest as error node
                                            and/or InitResult::not_entitled
```

## Launcher side

### Choosing the owning account

- `src/launcher/core.cpp` — `Core::owner_for()` (around line 1583) picks the
  account whose library contains the game, honoring an explicit
  `owner_pick_` first, then the active account.
- `Core::game_owners()` (around line 764) is backed by the cached library
  entries in `src/common/library/`.
- `Core::launch_choice()` (around line 770) resolves the account for a launch.

### Launch is not gated on ownership

`Core::launch_game()` (around line 1637) states the policy directly:

> Any installed game launches; the account only decides whose platform answers
> the game gets.

The only blocking status is `LaunchStatus::reconnect` (line ~1643). So an
imported or installed title still starts; whether it runs is up to its own
Platform calls.

The exception is App Sharing: `src/runtime/main.cpp` rejects `--shared-from`
(around lines 249-252) with "App Sharing is not supported; each launching
account must own the game".

### Credential broker

- `core.cpp` (around lines 1752-1757) constructs
  `ovrplatform::CredentialBroker(identity, key, runtime_secret_store(key),
  meta_http_transport())` and calls `prepare()`. Profile tokens stay in the
  launcher process; the runtime only receives a short-lived app token and
  identity.
- The runtime is spawned with `--account <key>` (around lines 1802-1807).
- Requests from the game are routed back over a pipe to the broker (around
  lines 1822-1834).
- `src/runtime/hle/ovrplatform/broker.cpp` — `CredentialBroker::prepare_locked()`
  (around line 308) documents the intent: *"Never a launch gate: without an
  account the game still starts and its own platform calls get that answer."*
  `handle()` answers the `"entitlement"` op at line ~380 by calling
  `provider_->entitlement()`; `valid()` (line ~332) fails with
  `identity_mismatch` if the vault's account changed mid-session.

### Ownership checks for adding and installing

These are real blocks, unlike launch:

| Purpose | Code | Meta query |
| --- | --- | --- |
| Add a game by store link | `Core::add_owned` (`core.cpp` ~1015), `Store::owned_listing` (`store.cpp` ~929) | `doc_id 6549406941839522`, `is_viewer_entitled` |
| Generic ownership | `Store::owns` (`store.cpp` ~948) | item listing, then whole library fallback |
| Download plan | `Store::owned_plan` (`store.cpp` ~956, `commerce.cpp` ~188) | item listing / whole library |
| Download manager | `src/common/download/manager.cpp` ~576, ~913 | `Store::owns` / `owned_plan` |

Representative errors:

- `store.cpp` ~967: "Meta says this account does not own this game."
- `core.cpp` ~1037: "Meta says this account does not own that game."
- `commerce.cpp` ~192: "Meta did not confirm ownership of this game."

`Store::library()` (`store.cpp` ~597) uses `doc_id 4850747515044496`; if Meta
fails that query (persistent 5xx for some large accounts) it falls back to
`Store::headset_library()` (`store.cpp` ~627) with
`client_doc_id 412097616712440770934752951129`, paged like a headset.

## Runtime side

### Provider selection

`src/runtime/hle/ovrplatform/library.cpp` (around lines 16-23):

- Launch through the launcher → `brokered_provider()` (pipe to the launcher's
  `CredentialBroker`; no vault access in the child).
- CLI / no broker → `owned_library_provider()` with
  `runtime_secret_store(account_key)`, which reads the vault directly and logs
  the "CLI credential fallback" warning.

`src/runtime/main.cpp` (around lines 455-475) requires the selected account to
be signed in (and not `needs_reauth` in broker mode) and requires an account key
when brokering.

### Call registration

`src/runtime/hle/ovrplatform/session.cpp`:

- Line ~254 registers `ovr_Entitlement_GetIsViewerEntitled` →
  `entitlement_handler`.
- `entitlement_handler` (line ~123) is a thin forward to
  `Provider::entitlement()`.
- `init_error()` (line ~145) maps errors to the guest enum: `unauthenticated`
  → `invalid_credentials`, `not_entitled` → `not_entitled`.
- `Session::pop()` (line ~718) builds the guest reply: an error node with the
  SDK error code, and for initialization an `InitResult` payload. Success logs
  "Delivered entitlement success" (line ~750).

### The actual check

`src/runtime/hle/ovrplatform/provider.cpp`, `OwnedLibrary::entitlement()`
(lines ~73-169):

1. Copy the entitlement credential; return `uninitialized` if absent.
2. Reject with `identity_mismatch` if the vault changed since `prepare()`.
3. POST `/graphql` with `doc_id 4850747515044496` (live active entitlements).
4. Verify the viewer id is numeric and matches the stored account id.
5. Walk `viewer.user.active_entitlements` (nodes or edges).
6. Find an entry whose `item.id` equals the app id.
7. Require a Quest platform:
   - `platform == "ANDROID_6DOF"`, or
   - `platform == "ANDROID"` with a Quest HMD name in
     `supported_hmd_platforms` / `supported_hmd_types`
     (`QUEST`, `MONTEREY`, `HOLLYWOOD`, `SEACLIFF`, `EUREKA`, `PANTHER`).
   Reject same-title Rift entitlements with `identity_mismatch`.
8. If `latest_supported_binary.package_name` is present, it must match the
   APK package.
9. Found → success. Not found and pagination is confirmed complete
   (`has_next_page == false`) → `not_entitled`. Otherwise try the fallback.

`OwnedLibrary::prepare()` (lines ~39-62) requires a valid app id, a package, a
valid binary id when present, and `version_code > 0`. It loads both the
identity and entitlement credentials from the vault, rejecting empty tokens and
account changes (`identity_mismatch`).

### Fallback: the app's store listing

`OwnedLibrary::item_entitlement()` (lines ~359-387) queries `doc_id
6549406941839522` with `{itemId, hmdType: EUREKA}` and reads
`is_viewer_entitled`. It returns "owned" / `not_entitled` only when the app id,
viewer id, and package all match; otherwise it returns no answer so the caller
reports `incomplete` rather than a false negative.

### Brokered provider

`src/runtime/hle/ovrplatform/broker.cpp`:

- `Brokered::prepare()` (line ~108) asks the launcher for app credentials over
  the pipe (`op: "credentials"`, with the app id the game declared).
- `Brokered::entitlement()` (line ~117) validates the session, then sends
  `op: "entitlement"`; the launcher performs the same live Meta query and
  returns the error code. Entitlement is requested only when the game asks.

## Error codes

`src/runtime/hle/ovrplatform/provider.h` (lines ~19-31):

| Code | Value | Meaning |
| --- | --- | --- |
| `unauthenticated` | -20001 | no signed-in account / token rejected |
| `not_entitled` | -20002 | account does not own this app |
| `unavailable` | -20003 | Meta or network unavailable |
| `invalid_response` | -20004 | malformed Meta reply |
| `identity_mismatch` | -20005 | account, app, or package changed |
| `incomplete` | -20008 | ownership could not be determined |

`src/runtime/hle/ovrplatform/abi.h` (lines ~15-22) defines the guest-facing
`InitResult`: `invalid_credentials = -8`, `not_entitled = -9`.

## Diagnostics

- `src/common/library/library.cpp` — `needed_meta_sign_in()` (around line 492)
  scans a runtime log for entitlement or user requests that failed with
  `-20001`, and for the "rendered a few frames then quit" / "polls forever for a
  user" patterns. It is a post-hoc explanation, not a gate.
- `src/launcher/diagnosis.cpp` (around line 35) maps
  `initialization failed error=-20001` to "The game needs a signed-in Meta
  account that owns it."
- `src/runtime/hle/ovrplatform/account_store.cpp` logs local vault stages
  (`vault-session`, `vault-load`, `vault-index`, `empty-token`) without leaking
  tokens or paths.

## Offline, local, and imported games

- `--account local` (or no account) yields an empty `Credential`: platform
  calls answer `unauthenticated` (-20001), not `not_entitled`.
- Imported APKs may lack a Meta app id. `read_app_identity()`
  (`provider.cpp` ~569) permits that shape, and platform calls get whatever
  Meta answers for the identity (or an unauthenticated/unknown result).
- `plan.json` is treated as identity input only, never as evidence of
  ownership (comment in `provider.h` ~58).

## Worked example: H3VR2 (imported, local account)

Observed with `E:\Venture Games\com.rustltd.h3vr2` (build `200502`, version
`20261029D`). Install state in `200502\plan.json`:

- `source: "import"`, `appId: ""`, `binaryId: ""` — no Meta identity in the
  plan.

Runtime trace (`%LOCALAPPDATA%\Venture\logs\runtime-com.rustltd.h3vr2.prev.log`,
a full run; the newest log exited earlier on a missing headset):

```
[ovrplatform] ovr_UnityInitWrapperAsynchronous guest_app_id=26291709480509388
[ovrplatform] initialize_async app_id_valid=true app_id_matches=false
[ovrplatform] using the app id the game declares (install plan: none)
[ovrplatform] ovr_Entitlement_GetIsViewerEntitled request=2 type=0x186b58b1
[ovrplatform] ovr_Entitlement_GetIsViewerEntitled request=2 type=0x186b58b1 error=-20001
[Unity] [MetaPlatform] Entitlement check failed: Venture: sign in to Meta again
```

What happens:

1. The game's Unity MetaPlatform calls `ovr_UnityInitWrapperAsynchronous` with
   its own app id, `26291709480509388`. Handled at
   `src/runtime/hle/ovrplatform/hle.cpp:317` and `:40` →
   `Session::initialize_async` (`session.cpp:617`) → `Session::validate`
   (`session.cpp:389-397`), which adopts the declared id because the plan has
   none.
2. The install was launched by the launcher with the credential broker
   (`launcher.log`: "Launched Quest application com.rustltd.h3vr2 using
   credential broker"), so the provider is `Brokered`, not `OwnedLibrary`.
3. `ovr_Entitlement_GetIsViewerEntitled` is registered at `session.cpp:254`
   → `entitlement_handler` (`session.cpp:123`) → `Brokered::entitlement`
   (`broker.cpp:117-132`), which sends `op: "entitlement"` to the launcher.
4. The launcher's `CredentialBroker::handle` (`broker.cpp:355-406`) answers
   from `provider_` at line 380. With no Meta account signed in (`accounts\`
   contains only `.lock`) and account key `local`, `provider_` is null, so the
   reply is `identity_.error.code` = `-20001` from lines 376-379. No GraphQL
   request is made.
5. The runtime delivers `-20001` to the game; the launcher's exit report says
   "It needs a Meta account..." and `diagnosis.cpp` maps it to the same advice.

If that install is launched with a signed-in account that owns H3VR2, the same
branch reaches `OwnedLibrary::entitlement` (`provider.cpp:73-169`) for app id
`26291709480509388`, with `item_entitlement` (`provider.cpp:359-387`, doc
`6549406941839522`) as the fallback.

The game-originated call site is inside `libovrplatformloader.so` usage
compiled into the Unity IL2CPP binary, so the observable call is in the runtime
log rather than project source.

## Key files

| File | Role |
| --- | --- |
| `src/launcher/core.cpp` | account choice, broker setup, spawn, add/install checks |
| `src/common/meta/store.cpp` | live ownership queries (`owns`, `owned_plan`, `owned_listing`, `library`) |
| `src/common/meta/commerce.cpp` | download plan ownership check |
| `src/common/download/manager.cpp` | per-job ownership check |
| `src/runtime/hle/ovrplatform/session.cpp` | registers the guest call, delivers the result |
| `src/runtime/hle/ovrplatform/provider.cpp` | `OwnedLibrary` — the live entitlement query |
| `src/runtime/hle/ovrplatform/broker.cpp` | launcher-side broker and runtime-side brokered provider |
| `src/runtime/hle/ovrplatform/account_store.cpp` | vault adapter for CLI/direct launches |
| `src/runtime/hle/ovrplatform/provider.h` | error codes, provider interface |
| `src/runtime/hle/ovrplatform/abi.h` | guest `InitResult` values |
| `src/common/library/library.cpp` | post-hoc diagnosis of refused sign-in |

## Tests that cover this

- `tests/test_launcher.cpp` — entitlement snapshot parsing, completeness, and
  `needed_meta_sign_in()`.
- `tests/broker_http_test.cpp` — broker asks for entitlement only when the game
  does, and identity mismatches.
- `tests/dlc_test.cpp` — `is_viewer_entitled` owned/unowned paths.

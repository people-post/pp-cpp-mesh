# Media relay seats — the client's side (contract)

**Tier:** contract  
**Status:** Draft  
**Date:** 2026-12-25  
**Related:** pp-specs [`contracts/media/MEDIA_FRAMES.md`](https://github.com/people-post/pp-specs/blob/main/contracts/media/MEDIA_FRAMES.md) § Seats and keys (the wire), [THREADING.md](../THREADING.md), [ERRORS.md](../ERRORS.md)

## Purpose

How a caller of the mesh's media relay client takes a **seat** at a relay (control v2) and moves it to its next key.
A seat proves a relay-bound session key: the relay names the session by a `name` made for that relay alone, and
admits a seat that holds a `seat_key` for it. The wire, the derivations and the relay's rules are MEDIA_FRAMES'.
This page is the library's side of that: who makes what, when the mesh asks for it, and what it answers.

## Who makes what

| | Made by | Held by the mesh |
|---|---|---|
| `name` (16 bytes) per relay | the caller | for the seat's life, as wire text |
| `seat_key` (32 bytes) per relay | the caller | only while one message is written; wiped after |
| `key_id` | the relay, from the key | never (the relay keeps it) |
| the session id and the secret the key comes from | the caller | never |

The mesh never derives a client's `name` or `seat_key`: the caller gives them, through a function it passes with the
request (the **seat function**). The relay keeps its own `name` derivation for one use only: an older seat (control
v1) names its session by its id, which the relay names under its own PeerId, so older and keyed seats of one session
meet (MEDIA_FRAMES § Older seats).

## The seat function

```cpp
enum class MediaRelaySeatAsk : uint8_t { Name, NameAndKey };

using MediaRelayName = std::array<uint8_t, 16>;
using MediaRelaySeatKey = crypto::SecretArray<32>; // never a string; wiped when it goes

struct MediaRelaySeatAnswer {
  MediaRelayName name;
  std::optional<MediaRelaySeatKey> seat_key; // set when asked NameAndKey
};

using MediaRelaySeatFn =
    std::function<std::optional<MediaRelaySeatAnswer>(const std::string& relay_peer_id, MediaRelaySeatAsk ask)>;
```

| Rule | |
|---|---|
| Argument | The relay's PeerId (base58) **as the link that carries the seat's channel authenticated it**, never the key it was dialled by. It is read once, when that channel is bound: the link the dial key resolves to then must carry that channel open, or no seat is asked and the quote or attach fails `LinkFailed`. A seat's key is therefore only ever written to a channel on a link to the relay it was made for; if that link ends, so does the channel, and nothing more is sent on it. |
| When `Name` | At each quote: a call quotes several relays and takes a seat at one; no key goes to the others. |
| When `NameAndKey` | At the attach (the chosen relay only), and at each `Rekey`. |
| Empty answer | The mesh sends nothing: the quote or attach fails `NoSeatAnswer`, a `Rekey` answers `NoAnswer`. |
| A `NameAndKey` answer without a key, or a name other than the quote's | Treated as an empty answer. |
| Thread | The mesh io lane ([THREADING.md](../THREADING.md)). There **the io lock is held** (the lane runs its tasks and channel callbacks under it); the client's own lock is not. Never inline in the caller's own call (`Rekey`, the quote and attach starts): those post to the io lane and return. One exception: `AttachAsLocalSeat`, which answers at once, calls it inline on the caller's thread, holding no mesh lock at all. |
| Blocking | Must not block or wait on the mesh (it runs on the lane the mesh needs to answer). |
| Locks | Take no lock in the function that you ever hold while calling into the mesh: `Detach`, `AttachAsLocalSeat` and a stop take the io lock, and the function may be running under it. |
| Re-entry | Must not call `Detach`, `AttachAsLocalSeat` or close the client from inside the function. |
| After `Detach` | Once `Detach` returns, or the client is closed, the function is never called again and no call of it is still running (`Detach` from another thread waits for a running call to return). |
| After its request ends | Once a quote or an attach has answered a failure, or was cancelled, the function it carried is not called again for it; nor that of a seat that was replaced or lost. |
| Key copies | The mesh writes the key to the wire text, sends it and wipes both; it keeps no copy. |

## Quote and attach

A keyed quote is a `MediaRelayQuoteRequest` with its `seat` set: the request's terms as today (participants, rates,
levels, `data`, `publishers`) and its seat function; no session id. The attach is `StartSeatAttach` (the coordinator) or
`AttachSeatAsync` (`IMediaRelayClient`), given the quote as answered, the seat function and `v1_session_id`.

| Field | |
|---|---|
| `seat` | The seat function. Set: the quote and attach are keyed (control v2). |
| `v1_session_id` | Optional. Set: where the relay serves only control v1 (it answers `bad_version` and does not list 2), the mesh quotes and attaches there as an older seat under this id. Unset: such a relay fails the quote `VersionMismatch`, and the session id never reaches it. A relay that serves control v2 is never sent it, set or not. |

The quote answers which control version it was served at (`seat_version` 1 or 2); the attach that follows uses it.
A keyed attach asks the seat function again (`NameAndKey`) for that relay; its `name` must be the quote's.

A keyed attach answers a **seat handle** (`MediaRelaySeatHandle`, non-zero, never reused in the client's life) with
the attach result. The handle names that seat, and only it: a later attach, by this caller or another, replaces the
client's seat and the old handle answers `NoSeat`.

The client holds one seat. A later attach replaces it **when the relay answers that attach ok**, before the new
seat's data lane opens; observers hear `Replaced` then. Until that answer the old seat and its handle stay good: a
quote, or an attach the relay refuses or that fails before that answer, leaves them as they were. A new attach that
fails after it (its data lane does not open in time) leaves no seat: the old one is already gone.

`Detach` (or a stop) ends a keyed quote or attach still in flight: it answers `Aborted`, whether its message was sent
or not, and its seat function is not called again.

The local seat (this node's own relay: `AttachAsLocalSeat`, the keyed form of `AttachAsLocalHop`) takes the same seat
function and answers a handle too, at once (it calls the function inline, above); it is never refused for room. A later
local or remote attach replaces it. A `Detach` or stop while its function is asked leaves no seat: it answers
`Aborted`.

## Rekey

```cpp
enum class MediaRelayRekey : uint8_t { Recorded, NotRecorded, NoSeat, NoAnswer, NotAttached };

void Rekey(MediaRelaySeatHandle seat, std::function<void(MediaRelayRekey)> done);
```

| Outcome | When |
|---|---|
| `Recorded` | The relay answered the seat's `key` ok (MEDIA_FRAMES: a key it already moved past is also answered ok and changes nothing). |
| `NotRecorded` | The relay refused the `key`, or did not answer within about 4 s, or its channel ended first (answered then). |
| `NoSeat` | That seat is gone: detached, lost, or replaced by another attach. |
| `NoAnswer` | The seat function answered nothing (or no key). Nothing was sent. |
| `NotAttached` | The client is not set up (not started, or closed). |

- `done` is called exactly once, on the mesh io lane, within about 4 s of the call (`kMediaRelayRekeyWait`), whatever
  the relay does; when the client stops first, on the stopping thread (`NotAttached`, or `NotRecorded` for a `key`
  already sent).
- The mesh does not send a `key` again: a caller wanting one retries with another `Rekey`. A caller whose `key`s keep
  going unanswered (`NotRecorded` for the wait, or every one past the 16 waiting) attaches afresh, as MEDIA_FRAMES says
  for a `key` with no `ok` within `G`.
- Rekeys of one seat are asked and sent in call order. A `Rekey` while an earlier one waits is sent at once; each
  `done` answers its own `key` (the relay answers a seat's messages in order). A `key` answered `NotRecorded` for its
  wait keeps its place until the relay's late answer comes, so the answers after it still meet their own keys. At most
  16 `key`s wait for the relay at once; past that a `Rekey` sends nothing and answers `NotRecorded`.
- `Rekey` asks the seat function for the relay of that seat (`NameAndKey`) and sends its key. A `name` other than the
  seat's answers `NoAnswer`.
- The local seat is rekeyed the same way (the function on the io lane); its outcome is `Recorded`, `NoSeat`,
  `NoAnswer` or `NotAttached`, never `NotRecorded`.
- An older seat (control v1) holds no key: `NotRecorded`, and it keeps its seat.

## Refusals

| Code (`MediaRelayErr`) | Wire | Caller's move |
|---|---|---|
| `KeyFull` | `key_full` | The key the attach carried seats as many peers as it takes at that relay. Retrying (at the same relay, with a newer key) is the caller's. |
| `HopRefused` | `refused`, `bad_request` | As today. `refused` also answers an older seat where the session, or the relay, admits none. |
| `Busy` | `busy` | As today: the relay is full, or the name holds as many seats as it takes (4 × P; P where the session admits older seats, since it links every seat to every other). |
| `VersionMismatch` | `bad_version` | The relay serves no keyed seat, and no `v1_session_id` was given. |
| `NoSeatAnswer` | — | The seat function answered nothing for that relay. |

## Vectors

In pp-specs (MEDIA_FRAMES § Vector cases), read by `media_relay_seat_vectors_test.cpp`:

- `media_relay_seat_vectors.json`, the caller's: the relay's own `name` derivation and the wire text of `name` and
  `seat_key` are tested against its `names` and `seat_keys`.
- `media_relay_key_id_vectors.json`, the mesh's: the `key_id` of each of those seat keys.
  `PP_WRITE_MEDIA_RELAY_KEY_ID_VECTORS=<path>` writes it, only for a new case.

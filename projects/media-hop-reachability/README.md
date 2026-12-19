# Media hop reachability

> Moved here from the app it was written in, with the library; its decision ids (H001–H013) are unchanged.

**Status:** L1–L3 and the L3.25 punch shipped in Amp mesh; L3.5 multi-hop planned (parallel to the punch); L4 soft migration consume in progress  
**Owner:** Hongwei + agents  

**Related:** relay policy and calls stay with the app

## One-line goal

Peers (and soft migration) can **dial a media hop by PeerId** because the **Amp mesh stack** knows how to find and reach it — address lifecycle, NAT, punch, circuit — not because call signaling invents a second dial toolkit.

## How the pieces fit

```mermaid
flowchart LR
  subgraph stack [This project — Amp mesh]
    Book[Address book]
    Ads[Advertised addrs]
    Punch[ACP punch]
    Cir[Circuit bridge]
  end
  subgraph mesh [p2p-mesh — policy]
    Elig[Eligible hops + scope]
    Quote[Quotes + budgets]
  end
  subgraph calls [p2p-av-calls]
    SM[Soft migration]
  end
  Ads --> Book
  Punch --> Book
  Book --> Cir
  Punch --> SM
  Elig --> SM
  Cir --> SM
  Quote --> SM
```

| Question | Where to read |
|----------|----------------|
| How does dial-by-PeerId work? | [DESIGN.md](DESIGN.md) |
| Amp Coordinated Punch | [HOLE_PUNCH.md](HOLE_PUNCH.md) |
| Circuit R1 rendezvous (multi-candidate meet) | [CIRCUIT_R1_RENDEZVOUS.md](CIRCUIT_R1_RENDEZVOUS.md) |
| Multi-hop circuit protocol | [MULTI_HOP_CIRCUIT.md](MULTI_HOP_CIRCUIT.md) |
| Who may relay, scope, pricing | The app's mesh policy and relay scope |
| What's in the repo today? | [CURRENT_STATE.md](CURRENT_STATE.md) |
| Build order | [PHASES.md](PHASES.md) |
| Why we chose X | [DECISIONS.md](DECISIONS.md) |

## Ownership (locked)

| Layer | Owns |
|-------|------|
| **Amp + the mesh (`src/`)** | Discovery, listen/observed addrs, reachability probes, punch, circuit, dial |
| **The app's mesh policy** | Who may be a hop (contacts ∪ seed), **relay scope / domain bridging**, budgets, incentives, settle; introducer eligibility policy |
| **The app's calls** | Soft migration / attach **consume** “is dialable?” |
| **This project** | Spec for the **in-stack** program; thin consume notes |

**Out of scope here:** App-only `call_hop_addrs` / ICE-like gather over chat. Relay scope, bridge score, and scope escalation — the app's mesh policy.

## Documents

| File | Purpose |
|------|---------|
| [DESIGN.md](DESIGN.md) | **Authoritative spec** — stack model, consume API, ownership |
| [HOLE_PUNCH.md](HOLE_PUNCH.md) | Amp Coordinated Punch plan |
| [CIRCUIT_R1_RENDEZVOUS.md](CIRCUIT_R1_RENDEZVOUS.md) | Dialer-authoritative R1 meet when many relays — H011 / L3.1 |
| [MULTI_HOP_CIRCUIT.md](MULTI_HOP_CIRCUIT.md) | Multi-hop circuit plan — today single-hop |
| [DECISIONS.md](DECISIONS.md) | ADRs (H001+) |
| [PHASES.md](PHASES.md) | L0–L5 checklists |
| [CURRENT_STATE.md](CURRENT_STATE.md) | Gap vs stack today |

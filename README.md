<div align="center">

# EOS Reimagined

### *The FOSS alternative to EOS.*

<img src="assets/logo.svg" alt="EOS Reimagined logo" width="230">

</div>

## AI Disclosure + Call For PRs/Maintainers!
_This project has been receiving a lot of attention recently. I want to fully disclose that I used AI to develop a large part of this project over the summer, but **I am working to desloppify everything** and get it into a good state by **January 15, 2027**. The eventual hope is that game developers can use this SDK instead of Epic's entirely, and we could potentially even integrate this project with open-source split-screen/LAN party/couch gaming projects as well. However, as a busy PhD student, this is only a side project for me, so **I welcome PRs, contributions, and co-maintainers**._

_I've also seen many people ask about **a Steam emulator version** of this project. The thing is, Goldberg already exists and is open source, so I don't see a need to reinvent the wheel. However, I could see a use case where a game that uses both Steam and EOS calls *could* end up with two unrelated identities. So, we would need a way to integrate Goldberg such that EOSR's identity and LAN mesh are unified under a single API. Then, a game that logs into EOS with a Steam ticket (which is surprisingly common) would only see one consistent player on both sides and work offline end to end. But whether that would require forking Goldberg, reimplementing the Goldberg interface entirely, or refactoring EOSR entirely still remains to be decided._

_Once the refactoring is complete and the first beta releases in January, **I will be renaming this repository**. I don't want it to have any affiliation with Epic. EOSR will exist as its own standalone API that happens to implement everything Epic originally had, plus additional features. Whether we continue to support Epic-native calls for future EOS releases is something we will decide later._

## Purpose

[Epic Online Services](https://onlineservices.epicgames.com/sdk) (EOS) is the de facto solution for peer-to-peer connectivity in small, indie titles, mostly because it "just works." It's free and cross-platform, and as a developer, you just ship your game against the EOS SDK. Epic's backend handles the rest: accounts, matchmaking, lobbies, sessions, and the peer-to-peer connections between players. The catch is that all those features live on Epic's servers. When those servers go away because the service is sunset, the game is delisted, or the publisher moves on, the multiplayer goes with them, even for players who legitimately own the game and still have working copies. For this reason, the [Stop Killing Games](https://www.stopkillinggames.com/) (SKG) movement has gained significant traction within the open-source community for modifying disserviced games' netcode to enable online play again. As firm believers in the Stop Killing Games movement, we believe there needs to be an alternative: EOS Reimagined (EOSR) serves as an open-source drop-in replacement for the EOS library designed to keep multiplayer and co-op gaming alive without relying on Epic's servers for connectivity: no account; no login; no cloud; just the game facilitating a connection between clients.

## how to use
download [latest build](https://github.com/anishgoyal1108/EOS-Reimagined/releases) and replace `EOSSDK-Win64-Shipping.dll` in game folder with EOSR dll (or the .so file if linux native no proton) 

## How it works

### High-level overview
EOSR exports the same flat C API as the real SDK, so a game that stays within the surface we have implemented cannot tell the difference: it loads the library, calls `EOS_Initialize` and `EOS_Platform_Create`, grabs interface handles, and ticks the platform once a frame, exactly as it would against Epic's DLL. Interfaces we haven't ported over yet are "stubbed" under `EOS_NotImplemented` (for most games, this is non-fatal). For a full list of which calls have been implemented, consult [the roadmap](https://anishgoyal1108.github.io/EOS-Reimagined/users/roadmap.html).

The entire library is written using C++11 stdlib and nothing newer. This serves two purposes:

1. In line with the SKG, we want our drop-in replacement to be compatible with *all* EOS titles, even the oldest ones that use the oldest releases of the SDK
2. Since the stdlib doesn't have any OS-specific quirks, the source tree produces both the Linux `.so` and the Windows `.dll`, and hence, there is no need to disambiguate between Linux and Windows
   - Side note: it turns out that it's completely kosher to run the Windows-native EOSR `dll under Proton on Linux (gotta love compatibility layers!). If you're using Linux, note that "Linux-native titles" that don't require Proton are pretty rare, so 9 times out of 10, you'll probably only need the Windows DLL. And in any case, you can always run those Linux-native titles under Proton _anyway_, so you can download the Windows dll once, copy it as needed, and forget about it.

### Networking
EOSR doesn't use accounts. The first time it runs, it creates a small profile file holding a cryptographic key, and that key _is_ your player. Practically, this means that there's virtually zero verification of who a player is. Your key is completely random and isn't tied to an account, a person or a copy of the game, so anyone can become a brand-new player just by deleting their profile file, and anyone who copies your profile becomes you. But this feature is still desirable, since for split-screen gaming you could run several copies of the game on one machine, and each copy would have its own profile. So you could create a bunch of "pre-generated profiles" for each instance of the game you're running concurrently, each with its own save data.

When you launch a game, EOSR announces itself on your local network and looks for other copies of the same game. When it finds a copy, the two prove their identities to each other and open an encrypted connection. From then on, everything the game would normally send through Epic's servers (lobbies, sessions, presence, game traffic) goes directly between players. The connection is completely P2P with all players connecting to the lobby host.

See [the wiki's internals section](https://anishgoyal1108.github.io/EOS-Reimagined/developers/internals/) for more details on the networking protocol. The most important takeaway is that **EOSR assumes all players are on the same LAN.** If you wanted to connect to your friends over the Internet, you should probably use something like Tailscale or Hamachi.

## limitations
While we are doing the best we can to make EOSR feature-parity with the native Epic interface, there are a couple of fundamental limitations that I don't see us getting around in any way:

1) **no anti-cheat support/ownership attestation:** EOSR doesn't support Easy Anti-Cheat (EAC), and there are no plans to. It's _literally impossible_: all EAC-related calls in EOS use **game-specific triggers and enforcements** that the developer pre-registered in Epic's developer portal, and EOS also uses Epic's servers to verify that information. Similarly, EOSR cannot distinguish between pirated and legitimate game copies, whereas developer-customized, native EAC checks *could* include ownership attestation and refuse to start multiplayer entirely if those checks aren't met.

2) **EOSR does not talk to Epic:** since EOSR is completely p2p and never connects to Epic's servers, we can never guarantee that some obscure feature that is soft-locked behind Epic's servers/databases (such as live data retrieval/leaderboards for a title) would be possible to reimplement. Under this rationale, we cannot guarantee, and generally do not expect, that someone running EOSR can play with someone running the _actual_ EOS SDK. In other words, EOSR can only talk to other EOSR clients.

## piracy and cheating
**EOSR is for keeping games playable. We do not support using EOSR to play cracked copies of games or develop cheats.** This project shall *only* be used as follows: 

1) **Split-screen, couch co-op and multiple local sessions** for games that don't support them natively, or whose online features are dying. Think LAN parties for a game whose servers went dark, or getting two copies on one PC to see each other for co-op the developer never shipped. Some great communities already work on this, and we encourage you to check them out (*e.g.,* [SplitScreen.me](https://splitscreen.me), [Nucleus Co-op](https://nucleus-coop.github.io) and [PartyDeck](https://github.com/partydeck/partydeck)). The hope is to eventually integrate EOSR directly into these tools.

2) **Keeping small groups connected.** Friends and communities can keep playing together after a game's official servers are gone, without depending on anyone's backend. For now, that means playing on the same local network.

3) **Small indie game devs who don't want to rely on Epic.** With the current caveats in mind (no explicit anticheat support or ownership attestation or live data feeds), we welcome indie game devs to try our shared library in their games and give us their feedback 

## Acknowledgments

This project wouldn't exist without Nemirtingas, who spent years working on a functional EOS emulator. We also thank the following communities for their pivotal work in making co-op gaming a reality and reducing planned obsolescence in gaming as a whole: Stop Killing Games, SplitScreen.me, Nucleus Co-op, and PartyDeck.

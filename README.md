<p align="center">
    <a href="https://github.com/has207/xenia-edge/tree/edge/assets/icon">
        <img height="256px" src="https://raw.githubusercontent.com/has207/xenia-edge/edge/assets/icon/256.png" />
    </a>
</p>

<h1 align="center">Xenia Edge - Xbox 360 Emulator</h1>

Xenia Edge is yet another experimental fork of the Xenia emulator, originally based on [Xenia Canary](https://github.com/xenia-canary/xenia-canary). Edge builds have evolved far beyond Canary in many areas, starting from the UI and ranging to kernel emulation, networking, graphics backend features, JIT improvements, arm64 and macOS support, and many others. Exact differences are hard to pin down any longer due to how extensive they are and how much has been ported back into Canary over time to various degrees. In general Edge will run more games, and run them better, but this code is under active development and there are always regressions so YMMV.

## Compatibility

All known games should at least get to gameplay, render correctly, and run at their target framerates or better. Exceptions are tracked in the [wiki](https://github.com/has207/xenia-edge/wiki/Known-Compatibility-Issues).

Releases
--------
[Latest](https://github.com/has207/xenia-edge/releases/latest) ◦ [All](https://github.com/has207/xenia-edge/releases)

Online Play
-----------
[Live Sessions Dashboard](https://has207.github.io/xenia-edge/sessions/) ◦ [Leaderboards Dashboard](https://has207.github.io/xenia-edge/leaderboards/)

Discord
-------
Discuss issues and dev topics or find online matches in [Xenia Edge Discord](https://discord.gg/wBwSgHzne4)

FAQ
---

- Q: How to play Xbox Live games online?<br>
  A: Edge doesn't use Xbox Live servers, Edge instances find and connect to each other directly instead. Live multiplayer works on the local network and over the internet with the default settings and a signed-in profile, which games then see as connected to Xbox Live. Profiles made in Edge are Live-enabled, an older one needs ```Live Enabled``` checked in ```Profile/<your gamertag>/Edit...```. Public sessions show up in the game's own matchmaking for players anywhere, and the [Live sessions page](https://has207.github.io/xenia-edge/sessions/) (also under ```Help/Live sessions...```) and the players online count in the game library show which games people are playing right now. To play with friends, invite them from a Discord chat: with the Discord desktop app running and Discord Rich Presence turned on. If you already have friends to play with use your own server, or find people to play with in the [Xenia Edge Discord](https://discord.com/channels/1580815544154595380/1580816339029725404). The **+** button in the chat offers an invite while your session has room, private sessions included. Accepting starts the game on their end and joins your session, as long as the game is in their library and they have run Edge at least once. Edge asks your router to forward the ports it needs with UPnP. If two players still can't connect, the log says why, usually a strict NAT on one side that turning on UPnP on the router or forwarding a port fixes. To keep your sessions on the local network set ```network_live_local_only = true```. Live only connects Edge instances and can't reach real consoles, for those see System Link below.

- Q: Are Xbox Live parties and voice chat supported?<br>
  A: In-game voice chat works, party chat doesn't. To set up a headset, choose a microphone, an output or both under ```Voice/Headset```, or under Voice Chat in the Guide menu while playing. Games then see it on the first controller. In place of party chat use Discord: a Discord call with the people you're playing with stays up across games the way party chat did, and you can invite them to your session from the same chat.

- Q: How to use System Link?<br>
  A: System Link works without any configuration with other Edge instances on the same network, using the default ```network_transport = "tunnel"```. If that's all you care about you can stop reading here. To play with real consoles, or System Link over the internet, you need [XLink Kai](https://www.teamxlink.co.uk/), which is the only way Edge can reach consoles. Run the Kai engine somewhere on your network, most likely the same PC you're running Xenia on, and set Network Mode to ```kai``` in the settings (```network_transport = "kai"```). For remote players, add each other as friends in the Kai Engine interface, or all join the same Kai arena for the game. On RGH/JTAG consoles you have to disable the Nova plugin in Aurora as that replaces normal System Link on the console. Kai can also run on another machine, which needs "Allow remote DDS connections" in its settings and ```network_kai_engine = $IP_OF_PC_RUNNING_KAI``` on every Edge instance, but again you don't *need* Kai for Edge-only play on one network. Shadowrun, Lost Planet Colonies, Aliens: Colonial Marines and Universe at War: Earth Assault can also play System Link with consoles and Windows PCs on the local network with ```systemlink_cross_platform = true```.

- Q: How to run original Xbox games?<br>
  A: OG Xbox games are supported in the same manner they are on a real console, more precisely an RGH/JTAG console, through ```xefu```. You will want to search for how to run them there, the same information applies here. Start [here](https://consolemods.org/wiki/Xbox_360:Original_Xbox_Games_Compatibility_List). In other words, you'll likely want the "patched" xefu builds that remove restrictions on what games they support. Keep in mind xefu is not a single executable but a "family" where ```xbox.xex``` is the console's dispatcher that selects the appropriately whitelisted ```xefuN.xex```. These have all been community patched to run other games, so you'll want to figure out how it's done on RGH/JTAG setups and mostly follow those instructions. Do not expect compatibility/performance to be quite as good as a real console quite yet, it is still a work in progress, but many games should be playable.

- Q: How to run Xbox Live Indie (XBLIG) games?<br>
  A: XBLIG titles require an XNA runtime and launcher. The launcher comes with the system files, which you can install with ```Tools/Install System Files```. As for the runtime, it's an update for the launcher and you will need to get it the same place you find XBLIG titles themselves. Install the update with ```Tools/Install Content...```. The titles are not proper game packages like everything else and instead install as DLC content for the launcher. You can install them the same way or add the packages where they are with ```File/Add Games...```. Either way each one gets its own entry in the game list and starts from there or from the dashboard's My Games.

- Q: I found some recommended Xenia settings for a game online, should I apply them in Edge?<br>
  A: No, don't do that. Edge will run best with default settings, with a few specific exceptions. The only things you should tweak, unless you know what you're doing, are resolution scale and the handful of other options presented in the Settings menu. Advanced settings are mainly for debugging and will likely cause issues. Settings from Xenia Master or Canary do not necessarily mean the same things in Edge and can cause problems when used without proper understanding.

- Q: Why are translations into language X so bad?<br>
  A: They're AI-generated, if you speak the language and want to help edit the relevant .po file in the assets directory and submit it. If you don't know how to use git then just open a bug and attach the fixed .po file. Best way to edit those is with a program called Poedit. Or just open a bug and tell me what translation is bad and how to improve it.

- Q: Should I use the Windows build with wine/proton on Linux?<br>
  A: The native build for Linux is quite competitive with Windows now and is recommended over wine/proton.

- Q: Why is macOS build not as capable as Windows / Linux?<br>
  A: macOS is the newest port, with a completely different CPU and GPU backends that have not had nearly the amount of testing of the other platforms. Many games will have issues on macOS that run and render fine on Windows and Linux. This is working as intended for now. No need to tell me about issues you find with the macOS port. I know.

- Q: Can you add ARM64 Linux or Windows builds?<br>
  A: Yes, and I choose not to, there is no need to send me PRs or requests for these builds. They will be made available when I'm ready to support them, in the meantime you can build from source if you really want to run them.
  
- Q: Will you accept donations of money or games/hardware for testing?<br>
  A: No, this project is strictly a hobby and I would like to keep it that way. I pay for all games/hardware I test out of my own pocket and do not want to receive any compensation for my work on Xenia.


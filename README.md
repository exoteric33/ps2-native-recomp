<p align="center"><img src="assets/logo.svg" width="180" alt="ps2-native-recomp logo: a red low-poly crab"></p>

# ps2-native-recomp

Turns a PS2 game disc you own into a native Windows or Linux program by static recompilation: the code of the PS2's
main processor is translated to C++ and compiled, and the rest of the console is emulated. 114 games work as far as they
have been tested, 35 of them out of the box, with no game-specific code in the runtime. God of War II has been played from start to
end. **This project is at an early stage** and still changes a lot.

**How it works, from the disc to the picture: [read the explanation](#how-it-works).**

Questions or a game to report? [Join the Discord](https://discord.gg/FmfGys9a6c).

Built on [ps2-web-recomp](https://github.com/snuri00/ps2-web-recomp) by Samir Nuri (MIT).

https://github.com/user-attachments/assets/32487cfd-b222-4e72-9c46-1fe71fafbd08

**35 games ran out of the box, with no game-specific code in the runtime:** God of War, Gran Turismo 4, Tekken 4, The King of Fighters XI, God Hand, Ecco the
Dolphin: Defender of the Future, The Super Dimension Fortress Macross, Armored Trooper VOTOMS, Ben 10: Alien Force, Samurai
Western, Thunder Force VI, Raiden III, Heavenly Guardian, Shin Megami Tensei: Nocturne, Persona 4, Tales of the Abyss, Digimon World Data Squad, Football Kingdom, College Basketball 2K5, Castlevania: Lament of Innocence, Auto Modellista, Viewtiful Joe, Hudson Selection Vol. 4: Takahashi Meijin no Boukenjima, Robot Alchemic Drive, Altered Beast, Mister Moskeeto, Twisted Metal: Head-On, Quake III Revolution, Sonic Heroes, Return to Castle Wolfenstein: Operation Resurrection, SpongeBob SquarePants: Battle for Bikini Bottom, Tony Hawk's Pro Skater 3, Peter Jackson's King Kong, No One Lives Forever and Red Faction. *Out of the box* means nobody changed anything for these games: the
tool recompiled the disc as it is, and the game played (as far as it has been played, see [*What runs*](#what-runs)). Gran Turismo 4 needs one small build step that
unpacks its program; the runtime has no code for it.

**The goal is a universal tool:** any PS2 game, recompiled the same way, with no work for each game. When a game doesn't run
yet, the fix goes into the tool, so it helps every game.

**Don't expect every game to work on the first try.** Only about a hundred games have been tried so far, and each game uses the
console a little differently, so many still stop at a black screen, crash, or play with missing sound or wrong pictures.
When a game doesn't work, please send me a report (see [*Playtesters wanted*](#playtesters-wanted)): every report shows
me what to fix next, and one fix often helps several games at once.

Want to help? The [pinned issue](https://github.com/exoteric33/ps2-native-recomp/issues/178) lists tasks anyone can pick up, speed work included.

## What it does

- **Turns your disc into a PC game:** in the app, choose the disc image, press *Build*, then *Play*. You get a program of
  its own with a desktop shortcut. The app downloads its own build tools, so nothing has to be installed.
- **Windows and Linux**, drawing through Direct3D 12 or Vulkan.
- **Keyboard and mouse or a game controller**, with a quick menu (F1) and keys you can change.
- **Saving:** quick saves (F5 and F8) and the game's own memory card saves.
- **A clearer picture:** sharper text and HUD, smoother edges, picture styles to switch between (F2), and twice the
  resolution on a strong graphics card.
- **Widescreen and other patches** from PCSX2's community, picked in the app.
- **Smooth sound** when a game runs below full speed: it is stretched instead of chopped.
- **Nothing left out:** game code the first build did not see is translated while you play and kept for the next start.
- **One file to take along:** *Make one file* packs your built game and its disc into one file for another PC.
- **Two players over the network (experimental, off by default):** each at their own PC, in the same game. See [Netplay](docs/netplay.md).

## How far it is

Still early: the project went public on 28 October 2026. God of War II has been played from start to end. 113
other games play as far as testers got, among them God of War, Gran Turismo 4, Resident Evil 4, Silent Hill 2,
Shadow of the Colossus and Tekken 4 (the full list is in [*What runs*](#what-runs)). Most PS2 games have not been tried
yet, and some still stop at a black screen or crash. All 55 programs of a free PS2 test suite print exactly what a
real console prints. Since v0.1.0 there is a new, much faster way to draw the picture: see [*Two ways to draw*](#two-ways-to-draw).

## Why recompile instead of emulate

An emulator works like a whole PS2 inside your PC: while you play, it reads the game's code piece by piece and works out
what each piece means. This project does the biggest part of that work once, before you play: it translates the code of
the PS2's main processor into C++ and compiles it into a normal program. That gives you:

- **A real PC program for each game**, with its own shortcut, instead of an emulator with a game loaded into it.
- **No translating while you play:** the main processor's code is already translated, so the PC does not have to work
  it out piece by piece. That part is fast, but it is only a small part of the work (see below).
- **A game whose code can be changed:** fixes and improvements can go right into the game itself, not only around it.
  That is what opens the door to the ideas below.

### Two ways to draw

**New in v0.1.0: a much faster renderer.** PCSX2's graphics code is now built in, and the game's main code is still recompiled. The God of War fights I tested run more than twice as fast as before on my Intel laptop, and more than four times as fast at 4x resolution on an RTX 3070 Ti. It's new and off by default, so tell me if something looks wrong.

Under the hood, the rest of the console (graphics chip, vector units, sound, disc, controller, memory card) is rebuilt
in a runtime. My own renderer draws with WebGPU (wgpu-native, on Vulkan or Direct3D 12). [How that works](#the-graphics-chip).

## Ideas for later

Not promises, just where this can go:

- **More in the quick menu (F1):** resolution, picture look and 16:9.
- **60 fps** for games that run at 30, where the game allows it, and **mods** that change the game's code directly.
- **Faster than PCSX2** in every game, so more games reach full speed on built-in laptop graphics.
- **The Steam Deck and other handhelds:** Linux already works; it needs testing there.
- **More games:** every report shows me what to fix next.

## Offline runtime inspection

Developers can request exact screenshot frames and opt-in EE RAM window captures for repeatable offline recompilation
work. See [`docs/aot-window-capture.md`](docs/aot-window-capture.md). Capturing RAM does not itself prove that a
translated cache is complete or correct; the offline build and cache validation must establish that.

## What runs

Tried with real discs (mine are mostly US releases), as far as each was played; known problems are named in the row:

| Game | How far | Tested by |
|---|---|---|
| God of War II | **played from start to end**, with a game controller; keyboard and mouse work too, and so do quick saves and the game's own save | petarsti |
| God of War | plays well, not played through yet: from power-on through the menus and the opening film into the first fight on the ship, also in 16:9 | me |
| Gran Turismo 4 | plays well, not played through yet: from power-on through the film and the menus, and a whole race played | me |
| Resident Evil 4 | plays well, not played through yet: the menus, the opening, Leon in the forest | me |
| Silent Hill 2 | plays well, not played through yet: the opening at the rest stop and about 20 minutes of play from there but works fine| me |
| Shadow of the Colossus | plays well, not played through yet: played like 30 minutes that went very well | me |
| Grand Theft Auto III | plays well, not played through yet: from power-on through the first mission, and the game's own save and load work, also in 16:9 | Chewing_Character, me |
| Grand Theft Auto: Vice City | plays, not played through yet: from power-on through the opening film, the first streets and the first mission ("An Old Friend") | me |
| The Super Dimension Fortress Macross | plays well, not played through yet: menus and gameplay at about 60 fps (Windows 11, a laptop with Intel graphics, a game controller; [#3](https://github.com/exoteric33/ps2-native-recomp/issues/3)) | omegakatana92 |
| The King of Fighters XI | plays well, not played through yet: works perfectly | TsimpleD (Reddit) |
| God Hand | plays well, not played through yet: as far as the casino hub, no problems so far | theraineydaze (Reddit) |
| Tekken 4 | plays well, not played through yet: fights in Story Battle at 60 fps, only a short stutter when a fight starts (Windows 11, a Radeon RX 6800 XT, keyboard and mouse; [#8](https://github.com/exoteric33/ps2-native-recomp/issues/8)) | DevCrashDay |
| Tekken 5 | plays well, not played through yet: first a black screen, reported and tested by DevCrashDay and UserGit-2021 ([#6](https://github.com/exoteric33/ps2-native-recomp/issues/6)); after the fix I played a fight on Linux; a tester later played every mode for over 30 minutes at 60 fps, but the bonus games Tekken 3 (Arcade History) and Tekken: Devil Within close the program | DevCrashDay, UserGit-2021, me, Bugra06 |
| Armored Trooper VOTOMS (Japan) | plays well, not played through yet: the tutorial and the first mission at about 60 fps, and saves work; it slowed down once, the first time a new part loaded (Windows 11, a laptop with Intel graphics, a game controller; [#5](https://github.com/exoteric33/ps2-native-recomp/issues/5)) | omegakatana92 |
| Ben 10: Alien Force | plays well, not played through yet: works very well, no problems so far | Travani |
| Samurai Western (Europe) | plays well, not played through yet: from the opening film into the game at 49 to 60 fps, with short slowdowns while new parts appear; the US disc gets there too but slows down more (Windows 11, a laptop with Intel graphics, a game controller; [#19](https://github.com/exoteric33/ps2-native-recomp/issues/19)) | omegakatana92 |
| Thunder Force VI (Japan) | plays well, not played through yet: to the second boss, smooth (Windows 11, a laptop with AMD graphics, a game controller; [#21](https://github.com/exoteric33/ps2-native-recomp/issues/21)) | Pacioso |
| Raiden III | plays well, not played through yet: to the second stage, smooth (Windows 11, a laptop with AMD graphics, a game controller; [#25](https://github.com/exoteric33/ps2-native-recomp/issues/25)) | Pacioso |
| Heavenly Guardian (USA) | plays well, not played through yet: to the first boss, smooth (Windows 11, a laptop with AMD graphics, a game controller; [#28](https://github.com/exoteric33/ps2-native-recomp/issues/28)) | Pacioso |
| Ecco the Dolphin: Defender of the Future (USA) | plays well, not played through yet: the first level, smooth (Windows 11, a laptop with AMD graphics, a game controller; [#30](https://github.com/exoteric33/ps2-native-recomp/issues/30)) | Pacioso |
| Shin Megami Tensei: Nocturne (USA) | plays well, not played through yet: through the opening films to the subway, where you take control, at 60 fps (Windows 11, an RTX 3080, keyboard and mouse and a game controller; [#54](https://github.com/exoteric33/ps2-native-recomp/issues/54)) | dguillot-gh |
| Persona 4 (USA) | plays well, not played through yet: booted right in and played until you get home and take control, with a small hitch now and then (Windows 11, an RTX 3080, a game controller; [#52](https://github.com/exoteric33/ps2-native-recomp/issues/52)) | dguillot-gh |
| Crash of the Titans (USA) | plays well, not played through yet: about 6 minutes from power-on; gameplay, a cutscene and saving work, the cutscene at 60 fps with good sound | me |
| Devil May Cry | plays well, not played through yet: from power-on through New Game and the opening scenes into Mission 1, about 50 fps; fights, saving and later missions not tried ([#16](https://github.com/exoteric33/ps2-native-recomp/issues/16)) | me |
| Zone of the Enders (USA) | plays well, not played through yet: from power-on through the film and the menus into the first battle ([#24](https://github.com/exoteric33/ps2-native-recomp/issues/24)) | Pacioso, me |
| Robotech: Battlecry | plays, not played through yet: from power-on through the memory card save into the first mission; a tester saw sound stutter and frame drops when characters speak, which I could not reproduce ([#1](https://github.com/exoteric33/ps2-native-recomp/issues/1), [#7](https://github.com/exoteric33/ps2-native-recomp/issues/7)) | omegakatana92, me |
| Gundam vs. Zeta Gundam | plays, not played through yet: menus at full speed, a fight at 45 to 55 fps, a short pause the first time a new part loads ([#2](https://github.com/exoteric33/ps2-native-recomp/issues/2)) | omegakatana92, me |
| Kidou Senshi Gundam: Ichinen Sensou (Japan) | plays, not played through yet: from power-on through the logos, the opening film and the title into the first mission; it needs a memory card in slot 1 ([#61](https://github.com/exoteric33/ps2-native-recomp/issues/61)) | omegakatana92, me |
| Tales of the Abyss (USA) | plays, not played through yet: the opening films, the title and exploration at about 30 fps like the PS2, menus at 60 fps; battles not tried; at 2x resolution a dashed line shows along the bottom of the picture (SteamOS on a ROG Ally X, a DualShock 3; [#59](https://github.com/exoteric33/ps2-native-recomp/issues/59)) | Kush Peshin |
| Final Fantasy X International (Japan) | plays well, not played through yet: a tester is a third of the way in (Djose Temple) with few problems; on this project's code from power-on through the opening film into Zanarkand (Windows 11, an RTX 4070 Ti Super, an Xbox controller) | LazyPeasant, me |
| Digimon World Data Squad | plays, not played through yet: the opening film, menus, gameplay and a battle look and sound right; about 80 % of full speed on a very weak PC (Windows, Intel N100, 4 GB, 1x resolution, an Xbox 360 controller; Vulkan is as fast as Direct3D 12 there) | mizushucku |
| Football Kingdom | plays, not played through yet: no crashes; the crowd sometimes goes black for a moment and the free kick aiming arrow is half as wide as it should be | a tester, by mail |
| College Basketball 2K5 | plays, not played through yet: no glitches except one small sound stutter | a tester, by mail |
| Metal Gear Solid 3: Snake Eater (USA) | plays, not played through yet: from power-on through the title, New Game and the opening film, with sound, into the first scene you control in the jungle (played on my development build; the public code was run as far as the cargo hold). The first time you reach a new part the game freezes while its code is translated, from a few seconds to almost a minute; it does not freeze there again | me |
| Castlevania: Lament of Innocence (USA) | plays well, not played through yet: exploring the castle and fights at about 60 fps, and saves from a PCSX2 memory card load; some banding in the textures, less with soft texture filtering (SteamOS on a ROG Ally X; [#60](https://github.com/exoteric33/ps2-native-recomp/issues/60)) | Kush Peshin |
| Auto Modellista (USA) | plays well, not played through yet: the start, the film, the menus and an arcade race, smooth even with many cars | Bugra06 |
| Viewtiful Joe (Europe) | runs, not played through yet: the start, the film and the menus | Bugra06 |
| Hudson Selection Vol. 4: Takahashi Meijin no Boukenjima (Japan) | plays well, not played through yet: no bugs found | Bugra06 |
| Robot Alchemic Drive | runs, not played through yet: "works fine" | a tester on Reddit |
| Altered Beast (Europe) | runs, not played through yet: past the first enemy wave, smooth, slower around fire and smoke ([#68](https://github.com/exoteric33/ps2-native-recomp/issues/68)) | XOCX404 |
| Mister Moskeeto (USA) | plays well, not played through yet: through the fourth level at full speed with a game controller; a blurry rectangle in the films before the levels ([#76](https://github.com/exoteric33/ps2-native-recomp/issues/76)) | m3tabolic |
| Twisted Metal: Head-On (USA) | plays well, not played through yet: through the Cousin Eddy boss fight and levels of Lost at full speed with a game controller; one fire effect is wrong, small marks in films now and then ([#77](https://github.com/exoteric33/ps2-native-recomp/issues/77)) | m3tabolic |
| Quake III Revolution (USA) | plays well, not played through yet: many matches on four maps at full speed; textures look right since the mipmap update; the sky flickers and the first loading picture shows only its left half ([#78](https://github.com/exoteric33/ps2-native-recomp/issues/78)) | m3tabolic |
| Prince of Persia: Warrior Within (USA) | runs, not played through yet: through the opening on the ship to the first mini-boss at 60 fps (with a 60 fps patch); the sound stutters and lags while playing, the films are fine | Bugra06 |
| Sonic Heroes (Europe) | runs, not played through yet: halfway through Seaside Hill at 60 fps; short stutters and freezes now and then, and a rattling sound in the Team Sonic film | Bugra06 |
| Return to Castle Wolfenstein: Operation Resurrection (USA) | runs, not played through yet: into the first mission, smooth; many graphics bugs ([#79](https://github.com/exoteric33/ps2-native-recomp/issues/79)) | YaroslavValerySablin |
| Urban Reign (Europe) | plays well, not played through yet: menus, versus and team fights with knockouts, pause and saves, all five languages, at 4x and full speed in 480p (Windows 11, an RTX 4080 SUPER, a game controller); two bugs of the game itself need a patch file ([#62](https://github.com/exoteric33/ps2-native-recomp/pull/62)) | RatchetCinemaESP |
| Torrente 3: The Protector (Europe) | runs, not played through yet: the first part of the first level at 50 to 60 fps at twice the resolution, saves work; the first intro film plays at only 2 to 5 fps (tested with widescreen and NTSC patches) ([#85](https://github.com/exoteric33/ps2-native-recomp/issues/85)) | MrBinOff |
| SpongeBob SquarePants: Battle for Bikini Bottom (USA) | plays well, not played through yet: two hours at full speed (50 to 60 fps) with a game controller, through most of Downtown Bikini Bottom with the King Jellyfish boss beaten; no problems found ([#88](https://github.com/exoteric33/ps2-native-recomp/issues/88)) | m3tabolic |
| Cold Winter (USA) | runs, not played through yet: to the second level with a game controller; some visual bugs ([#55](https://github.com/exoteric33/ps2-native-recomp/issues/55)) | Rello00 |
| Tony Hawk's Pro Skater 3 (USA) | plays well: all levels played at full speed (60 fps) with a game controller; no problems found ([#92](https://github.com/exoteric33/ps2-native-recomp/issues/92)) | m3tabolic |
| Peter Jackson's King Kong (USA) | plays well: all levels and the dinosaur fights, about three hours, mostly at 60 fps with a game controller; the opening boat scene runs slow with stretched sound, and small horizontal lines show up ([#93](https://github.com/exoteric33/ps2-native-recomp/issues/93)) | m3tabolic |
| No One Lives Forever (USA) | plays well, not played through yet: to scene 7 at 60 fps with occasional dips, with a game controller; no problems found ([#94](https://github.com/exoteric33/ps2-native-recomp/issues/94)) | m3tabolic |
| Champions of Norrath (USA) | plays, not played through yet: a tester got to just before the end of Act 1 with no crashes; the surface runs well, but the underground parts and places with many torches and fire effects slow down a lot ([#57](https://github.com/exoteric33/ps2-native-recomp/issues/57), [#137](https://github.com/exoteric33/ps2-native-recomp/issues/137)) | davidsdullea, YurieKevin |
| Red Faction (USA) | plays well, not played through yet: about 3 hours (a third of the game) at full speed (about 30 fps) with a game controller; no problems found ([#107](https://github.com/exoteric33/ps2-native-recomp/issues/107)) | m3tabolic |
| Half-Life (USA) | runs, not played through yet: menus and maps at full speed; the missing sound in the maps is fixed since the update of 2026-11-14 ([#105](https://github.com/exoteric33/ps2-native-recomp/issues/105)) | ChuckBurry200 |
| Wacky Races: Starring Dastardly & Muttley (Europe) | plays well: played from start to end at full speed with a game controller, and at 60 Hz the picture fits the window without being cropped; at 50 Hz the picture shakes, so 60 Hz is the way to play it (Linux, a Radeon RX 6900 XT; [#129](https://github.com/exoteric33/ps2-native-recomp/issues/129)) | Roblox90864 |
| Resident Evil Code: Veronica X (USA) | plays well: **played from start to end twice** at 60 fps with a game controller, the second time with the new renderer, rated 4.8 of 5 by the tester; the two blur effects whose bottom half stayed frozen are fixed, and nothing else was found ([#135](https://github.com/exoteric33/ps2-native-recomp/issues/135)) | ultra-magic-peta |
| Mortal Kombat: Deception (USA) | plays well, not played through yet: the Konquest story mode with Shujinko at 60 fps, no problems found (Windows 10, an RTX 5050, keyboard and mouse; [#138](https://github.com/exoteric33/ps2-native-recomp/issues/138)) | udiorusfm-tech |
| Mortal Kombat: Armageddon (USA) | plays well, not played through yet: fights, Konquest and Motor Kombat, "runs perfectly fine" ([#26](https://github.com/exoteric33/ps2-native-recomp/issues/26)) | nahshongraham97 |
| Syphon Filter: Logan's Shadow (USA) | plays well, not played through yet: into gameplay, pretty smooth; the first start stays black for a few minutes while the game's code is translated (Windows 10, an RTX 4070 Ti Super, a game controller; [#147](https://github.com/exoteric33/ps2-native-recomp/issues/147)) | 2r1zt-byte |
| Steambot Chronicles (USA) | plays well, not played through yet: to the Hayabusa Plateau in 16:9 with no visual or game-breaking bugs, about 60 fps at 2x resolution; at 3x it slows to 20 to 30 fps, and some new areas slow down for a few seconds (Windows 11, an RTX 3050 laptop, keyboard and mouse and a game controller; [#148](https://github.com/exoteric33/ps2-native-recomp/issues/148)) | GoofyLackin69 |
| Silent Hill 4: The Room (Japan) | plays, not played through yet: the opening, the main menu and into the apartment at full speed (about 30 fps, like the PS2); a section of wall in the apartment shows through, a new memory card brings up a "no card, start anyway?" question (the left choice goes on), and the sound can drop out for a moment while new game code is translated (Windows 11, an Intel Arc A750; [#230](https://github.com/exoteric33/ps2-native-recomp/issues/230)) | AlexXT |
| The Fast and the Furious (USA) | plays well, not played through yet: "runs flawlessly" at 55 to 60 fps at 480p, the PS2's own resolution; at 720p 30 to 40 fps, since the graphics card does the drawing and a GTX 970 is near its limit there; a drop to 5 to 10 fps right after loading (Windows 10, a GTX 970, a game controller; [#238](https://github.com/exoteric33/ps2-native-recomp/issues/238)). An earlier test on a 2-core laptop with a GeForce 940MX ran at only 10 to 15 fps ([#63](https://github.com/exoteric33/ps2-native-recomp/issues/63)) | deltarnr15-sudo, Miyuki-17 |
| Gradius V (USA) | runs, not played through yet: first a black screen, now it works (Windows 11, a laptop with AMD graphics, a game controller; [#29](https://github.com/exoteric33/ps2-native-recomp/issues/29)); its films were a grid of one repeated tile until the update of 2026-12-28 ([#341](https://github.com/exoteric33/ps2-native-recomp/pull/341)) | Pacioso, penpenlovesrei-dotcom |
| HSX: HyperSonic.Xtreme (USA) | plays well, not played through yet: the first series of 6 races, held to 30 fps like on a PS2 (checked against a real PS2), and the films at normal speed (Windows 11, an RTX 3070, a game controller; [#44](https://github.com/exoteric33/ps2-native-recomp/issues/44)) | m3tabolic |
| Killzone (USA) | plays well, not played through yet: part of every level at full speed (about 30 fps), no bugs or crashes; a new level runs slowly for about its first minute while its graphics code is translated (Windows 11, a game controller; [#112](https://github.com/exoteric33/ps2-native-recomp/issues/112)) | m3tabolic |
| Seek and Destroy (Europe) | runs, not played through yet: the title, the tank selection and a short play, smooth; the tank's cannon sound plays since a fix (Windows 11, an RTX 3070, a game controller; [#106](https://github.com/exoteric33/ps2-native-recomp/issues/106)) | Upercat |
| Champions of Norrath (Europe) | runs, not played through yet: into the game and playing; the 3D animation in the main menu stands still, and online play does not work (the network adapter is not emulated) (Windows 11, an RTX 2060, a game controller; [#99](https://github.com/exoteric33/ps2-native-recomp/issues/99)) | sandroct |
| Medal of Honor: Vanguard (USA) | plays, not played through yet: the first mission and the start of the second with no real problems, about 60 fps, down to about 40 when you are hit; bright lines around the muzzle flash at 4x (not at 1x), fewer since an update, and the 16:9 patch stretches the view when aiming (Windows 11, a Radeon RX 9070 XT, a game controller; [#114](https://github.com/exoteric33/ps2-native-recomp/issues/114)) | ryzenpeak |
| Burnout Dominator (USA) | runs, not played through yet: the menus and races; car textures are missing, the screen turns white when braking, and the sound crackles now and then (Linux, a Radeon RX 6800, a game controller; [#126](https://github.com/exoteric33/ps2-native-recomp/issues/126)) | HenriHTTP |
| Call of Duty 3 (USA) | plays, not played through yet: the first mission at 60 fps; the letters on the typewriter keys and the graphics in the game look right since the fix of 2026-12-05 (Windows 11, a Radeon RX 9070 XT, a game controller; [#128](https://github.com/exoteric33/ps2-native-recomp/issues/128)) | dankensk |
| Grand Theft Auto: San Andreas (USA) | plays, not played through yet: to the third mission at 60 fps; on the first start the logos run at 1 to 5 fps until the game has loaded, and the films stutter (Windows 10, an RTX 5050, keyboard and mouse; [#136](https://github.com/exoteric33/ps2-native-recomp/issues/136)) | udiorusfm-tech |
| ATV Offroad Fury 3 (USA) | runs, not played through yet: the menus; loading a map stopped at 30 to 50 % in every mode, and since a fix training and a single event load and play ([#132](https://github.com/exoteric33/ps2-native-recomp/issues/132)) | sergiohodarf, me |
| Tom Clancy's Ghost Recon 2 (USA) | runs, not played through yet: the menus, the films and gameplay; gameplay is drawn at 30 fps as in PCSX2; its clock ran too fast until the update of 2026-12-23, not tried again by the tester yet (Windows 10, an RTX 4070 Ti Super; [#141](https://github.com/exoteric33/ps2-native-recomp/issues/141)) | 2r1zt-byte |
| Cowboy Bebop: Tsuioku no Serenade (Japan) | runs, not played through yet: first a black screen; since a fix of its sound driver "working flawlessly" (Windows 10, an RTX 4070 Ti Super; [#143](https://github.com/exoteric33/ps2-native-recomp/issues/143)) | 2r1zt-byte |
| The Simpsons: Road Rage (USA) | runs, not played through yet: smooth in the menus; in the game the speed dips into the 30s (Windows 11, a laptop with AMD Radeon graphics, keyboard and mouse; [#153](https://github.com/exoteric33/ps2-native-recomp/issues/153)) | Sonic200430 |
| Silent Hill 3 (USA) | runs, not played through yet: the first area at 30 fps; dark shapes come off Heather and objects where the shadows should be (Windows 11, an RTX 5070, a game controller; [#154](https://github.com/exoteric33/ps2-native-recomp/issues/154)) | cmw9ers |
| 21 Card Games (Europe) | runs, not played through yet: past the intro films into the game, with the controller working since two fixes (Windows, an RTX 3070 Ti, an Xbox Series X controller; [#161](https://github.com/exoteric33/ps2-native-recomp/issues/161)) | ripsnortntear |
| Digital Devil Saga (USA) | runs, not played through yet: the title, New Game and the opening film until you take control; the speech was slow at first, fine after *Make it faster*; with a Steam Controller the O button did not work (Windows 11, a Radeon RX 9060 XT; [#164](https://github.com/exoteric33/ps2-native-recomp/issues/164)) | malystryx1500 |
| PaRappa the Rapper 2 (Europe) | runs, not played through yet: the title and the stages at 4x and in 16:9, the 3D scenes clean since two fixes; a black box shows in the top left corner (Windows, an RTX 3060; [#196](https://github.com/exoteric33/ps2-native-recomp/issues/196)) | Sussybaka1018 |
| Crash Nitro Kart (USA) | runs, not played through yet: first it stopped at the intro film; since a fix the intro and the films in the game play (Windows 11, an RTX 2060; [#199](https://github.com/exoteric33/ps2-native-recomp/issues/199)) | paralhama, ripsnortntear |
| Bloody Roar 4 (USA) | **played from start to end**, with a game controller (Windows 11, an i7-3770K and a GTX 750 Ti; [#254](https://github.com/exoteric33/ps2-native-recomp/issues/254)) | udha19 |
| Ape Escape 3 (USA) | runs, not played through yet: a new game a third of the way in at a steady 60 fps with a game controller, small glitches in the pause menu (Windows 11, a Ryzen 7 9800X3D and an RTX 5060 Ti; [#248](https://github.com/exoteric33/ps2-native-recomp/issues/248)) | BleedWeed |
| 007: Quantum of Solace (USA) | runs, not played through yet: first a black screen; since a fix the first mission played to its end with no problems (Windows 10, an RTX 4070 Ti Super; [#87](https://github.com/exoteric33/ps2-native-recomp/issues/87)) | 2r1zt-byte, Rello00 |
| Harry Potter and the Chamber of Secrets (USA) | runs, not played through yet: first it froze after the intro and ran in slow motion; with the fixes a tester runs around in the game at full speed (the game itself shows 30 pictures a second), and at twice the resolution a bit below it (Windows 11, a laptop with Intel Arc graphics, keyboard and mouse; [#247](https://github.com/exoteric33/ps2-native-recomp/issues/247)) | Kindrede-Lab |
| Harry Potter and the Prisoner of Azkaban (USA) | runs, not played through yet: first a crash at the opening film; since a fix the game plays, early parts only so far; some textures look too rough and the speed dips now and then (Windows 10, an RTX 4070 Ti Super; [#146](https://github.com/exoteric33/ps2-native-recomp/issues/146)) | 2r1zt-byte |
| XGIII: Extreme G Racing (Europe) | runs, not played through yet: first it froze at the main menu; now the menus and a lap of a race, with some slowdown (Windows, a Ryzen 9 5900X and an RTX 3080 Ti) | Treman Buss |
| Primal (USA) | plays well, not played through yet: the first mission area and a fight, smooth at 50+ fps (Windows 11, an Intel Arc Pro B70, keyboard and mouse; [#282](https://github.com/exoteric33/ps2-native-recomp/issues/282)) | Deathnetworks |
| NHL Hitz 20-03 (Europe) | plays, not played through yet: menus, team and arena select, two periods with goals and replays, sound fine; the loading screen that hung after an early X on the stadium select screen works since the update of 2026-12-22 (Windows 11, a Radeon RX 7900 XTX; [#283](https://github.com/exoteric33/ps2-native-recomp/issues/283)) | Tatarflava |
| ESPN NHL 2K5 (Europe) | plays well, not played through yet: menus, profile and memory card, a quick game of about 8 minutes with goals, penalties, replays and the pause menu at full speed (Windows 11, a Radeon RX 7900 XTX; [#285](https://github.com/exoteric33/ps2-native-recomp/issues/285)) | Tatarflava |
| Forbidden Siren (Europe) | plays well, not played through yet: from power-on through the intro and the first stages; memory card saves, films with sound and subtitles, Sightjack and analog movement work; 3x with the 16:9 patch, PAL 50 Hz (Windows 11, a GeForce RTX 5080, a DualSense; [#290](https://github.com/exoteric33/ps2-native-recomp/issues/290)) | NictendoPro |
| WRC 4 (Europe) | plays well, not played through yet: races with the right picture at a stable 50 fps; in the first minutes after a build it can drop to about 35 while the game's code is still being translated (Windows 11, a Radeon RX 9070 XT, a game controller; [#127](https://github.com/exoteric33/ps2-native-recomp/issues/127)) | dankensk |
| Crash Tag Team Racing (USA) | plays, not played through yet: the first world and some side missions, between 30 and 60 fps; the many slow moments came from new vector programs and are fixed since the update of 2026-12-23, and so is the slow Driving Games menu; not tried again by the tester yet (Windows 11, an RTX 5060 Ti, a game controller; [#310](https://github.com/exoteric33/ps2-native-recomp/issues/310)) | BleedWeed |
| NHL Hitz 2002 (USA) | plays, not played through yet: the menus and a match, with the players and the rink drawn right since the update of 2026-12-22; on an M1 MacBook Pro between 10 and 60 fps (macOS, a game controller; [#308](https://github.com/exoteric33/ps2-native-recomp/issues/308)) | nbonfire, AsuraSerph |
| Unreal Tournament (USA) | plays well, not played through yet: through the 6th deathmatch map without problems, as fast as on a PS2 (Windows 11, an RTX 3070, a game controller; [#91](https://github.com/exoteric33/ps2-native-recomp/issues/91)) | m3tabolic |
| Ghosthunter (Europe) | runs, not played through yet: the first level played, at about 50 fps with drops around glow and water, on my own (slower) renderer (Windows 11, a laptop with an Intel HD 530, a game controller; [#318](https://github.com/exoteric33/ps2-native-recomp/issues/318)) | phantasmabvs |
| Atelier Iris: Eternal Mana (USA) | runs, not played through yet: up to the first town; the videos run at 59 to 61 fps since the update of 2026-12-24 (29 to 31 on my own older renderer), only the one before the opening still stutters; a fix for spoken lines that repeated their last syllable is in, not confirmed yet (Linux, a Steam Deck, a game controller; [#296](https://github.com/exoteric33/ps2-native-recomp/issues/296)) | Zero3K20 |
| Heroes of Might and Magic: Quest for the DragonBone Staff (USA) | runs, not played through yet: first a black screen; since the update of 2026-12-25 it works (Windows 10, an RTX 4070 Ti Super; [#321](https://github.com/exoteric33/ps2-native-recomp/issues/321)) | 2r1zt-byte |
| Dirge of Cerberus: Final Fantasy VII (Europe) | runs, not played through yet: first a black screen after the Square Enix logo; since the update of 2026-12-24 it "plays without any issues" (Windows 10, an RTX 4070 Ti Super; [#322](https://github.com/exoteric33/ps2-native-recomp/issues/322)); the USA version was tried up to its title screen | 2r1zt-byte, ripsnortntear |
| Rule of Rose (USA) | runs, not played through yet: first a black screen; since the update of 2026-12-24 it works, with the opening film (Windows 10, an RTX 4070 Ti Super; [#320](https://github.com/exoteric33/ps2-native-recomp/issues/320)) | 2r1zt-byte, ripsnortntear |
| Capcom Fighting Jam (Europe) | runs, not played through yet: fights at full speed with the new renderer at 3x; the characters' voices were missing until the update of 2026-12-26 ([#333](https://github.com/exoteric33/ps2-native-recomp/issues/333)) | Hellzio, ripsnortntear |
| Ratchet: Deadlocked (USA) | plays well, not played through yet: Dreadzone Station, the Battle Dome arena and Catacrom IV at 60 fps with the new renderer; after landing on a new planet it runs at about 22 to 30 fps until the planet's code is translated (an RTX 3070 Ti; [#289](https://github.com/exoteric33/ps2-native-recomp/issues/289)) | ripsnortntear |
| SingStar Summer Party (Europe, the Polish edition) | runs, not played through yet: songs sung alone and in a battle with the original SingStar converter and both microphones, and the points go to the right player; only tried with `--ntsc` (Linux, an Intel UHD 630, the switch `PS2_MIC1`; [#276](https://github.com/exoteric33/ps2-native-recomp/issues/276)) | Noneawe |
| Ape Escape 2 (USA) | runs, not played through yet: first it hung in level 1; since a fix the level plays, now at a steady 60 fps (Windows 11, a Ryzen 7 9800X3D and an RTX 5060 Ti, a game controller; [#259](https://github.com/exoteric33/ps2-native-recomp/issues/259)) | BleedWeed, ripsnortntear |
| Rayman 2: Revolution (USA) | runs, not played through yet: the menus, a cutscene and the start of the game at 60 fps; it was silent at first and has its full sound since a fix (Windows 11, a Ryzen 7 9800X3D and an RTX 5060 Ti, a game controller; [#256](https://github.com/exoteric33/ps2-native-recomp/issues/256)) | BleedWeed, ripsnortntear |
| Gitaroo Man (USA) | plays well, not played through yet: a few levels at 60 fps with full sound; the 3D scenes behind them fell apart at first and are whole since the update of 2026-12-29 (Windows 11, a Ryzen 7 9800X3D and an RTX 5060 Ti, a game controller; [#342](https://github.com/exoteric33/ps2-native-recomp/issues/342)) | BleedWeed |
| Ace Combat 04: Shattered Skies (USA) | plays well, not played through yet: 25 minutes at full speed with the new renderer, and it saves to its memory card; "works great" (Windows 11, a Ryzen 7 8840U with its Radeon 780M graphics, a game controller) | a player, from the app |
| Ace Combat 5: The Unsung War (USA) | plays well, not played through yet: 10 minutes at full speed at 3x in 16:9 with the new renderer; "works great" (Windows 11, a Ryzen 7 8840U with its Radeon 780M graphics, a game controller) | a player, from the app |
| Ace Combat Zero: The Belkan War (USA) | plays well, not played through yet: 9 minutes at full speed with the new renderer; "works great" (Windows 11, a Ryzen 7 8840U with its Radeon 780M graphics, a game controller) | a player, from the app |
| Call of Duty: World at War - Final Fronts (USA) | plays well, not played through yet: 42 minutes at full speed at 4x with the new renderer, and it saves to its memory card; "works great" (Windows 11, a Ryzen 7 8840U with its Radeon 780M graphics, a game controller) | a player, from the app |
| Minority Report: Everybody Runs (Europe) | runs, not played through yet: the menus, a new game that saves to its memory card, and the fights of the first level in 3D with the new renderer; until the update of 2026-12-23 it hung on black after the memory card screen (Windows 11; [#253](https://github.com/exoteric33/ps2-native-recomp/issues/253)) | Grim140, ripsnortntear |
| Street Fighter Alpha Anthology (USA) | runs, not played through yet: the first Street Fighter Alpha from the menu into a fight at 60 fps with the new renderer, also with the patch that lets the fights fill the screen (Windows 11; [#151](https://github.com/exoteric33/ps2-native-recomp/issues/151)) | Juan1980zero, ripsnortntear |
| Atelier Iris 2: The Azoth of Destiny (Europe) | runs, not played through yet: the options, the opening scenes and the first battle with the new renderer; the USA version showed a black screen in these places, the fix for that is in since the update of 2026-12-07 and not tried again by its tester yet (Windows 11; [#111](https://github.com/exoteric33/ps2-native-recomp/issues/111)) | MomoKozuki, ripsnortntear |

Known not to work yet (reported by playtesters, on my list to fix):

| Game | What happens | Reported by |
|---|---|---|
| Ben 10: Alien Force - Vilgax Attacks | first stopped at "Checking memory card"; now the first level plays to its end, then the loading before the second level never ends; an "error reading disc" message shows up while playing, and the sound in films is out of step ([#80](https://github.com/exoteric33/ps2-native-recomp/issues/80)) | Travani, spideythewebster |

All 55 programs of the free [ps2autotests](https://github.com/unknownbrackets/ps2autotests) suite print exactly
what the console prints (`python scripts/autotests.py`).

Not checked yet: most games from start to end, and most PS2 games in general.

## Playtesters wanted

I'm looking for people who try this with their own PS2 discs and tell me how it went: which games start, how far they
get, how fast they run, and what looks or sounds wrong. Every report helps, "it just worked" too, and so does every PC I
don't have, from weak laptops to big graphics cards.

1. Build a game you own (see *Get started* below) and play it.
2. When something looks, sounds or behaves wrong, press **F9** right there. It notes the spot, and the game goes on.
3. In the app press **Send a report**, add a note and press *Send*. Or open a
   [playtest report](https://github.com/exoteric33/ps2-native-recomp/issues/new?template=playtest.yml): the game,
   your PC, how far you got, what went wrong, and the text of `log.txt` and `info.txt` from the newest folder in
   `reports\`. If you'd rather not use GitHub, write to me at exoteric54@gmail.com.

Please don't attach disc images, save states or other files from the game; if I need more, I'll ask. Questions, ideas
and fixes are welcome too, as issues, pull requests or by e-mail.

## Get started on Windows

**With the app** (nothing to install): on this page press *Code*, then *Download ZIP*. Unpack all of it into a short
folder such as `C:\PS2Native` and double-click `Start.cmd` (Windows asks once whether to run it: press *Run*). Press
*Add a game*, choose the disc image (an `.iso`, or a `.zip` or `.7z` that holds one), press *Build*, then *Play*. The
first build downloads the build tools it needs (about 312 MB, from their official release pages) into that folder;
building a game takes several minutes. *Make desktop shortcut* puts the game on the desktop.

**From the command line** (for developers):

1. Install llvm-mingw (UCRT), CMake, Ninja, Python 3 and Git for Windows. `scripts\bootstrap.ps1` installs them with
   winget. No Visual Studio is needed.
2. In Git Bash: `bash scripts/setup.sh --native-only`
3. `bash scripts/port.sh mygame "/c/Games/My Game.iso" --native-only`
4. Run the line `port.sh` prints at the end, for example
   `build/native-mygame/ps2run.exe games/mygame/disc/BOOT.ELF --disc games/mygame/disc.iso --window --memcard mygame.ps2`

## Get started on Linux

You need git, clang, CMake, Ninja, Python 3, the SDL2 development files and a Vulkan driver. Then
`bash scripts/setup.sh --native-only` and `bash scripts/port.sh mygame "My Game.iso" --native-only`, and run the line it
prints. Checked on CachyOS with an NVIDIA graphics card.

**macOS:** [n0madic](https://github.com/n0madic) is the macOS maintainer: builds and tests it on an Apple Silicon Mac and looks after Mac issues and pull requests. GitHub also builds every change on macOS.

## Playing

- **F1** opens the quick menu (or hold Select, then Start on a controller): keys, quick save and load, full screen. Keys can be
  changed there or in `keys.ini`.
- Keyboard and mouse: **W A S D** is the left stick, the mouse buttons, **Space**, **E**, **Q**, **F** and **Shift** are the
  game's buttons (the F1 card shows which is which), **Esc** is Start.
- A game controller works too (any controller SDL knows). In the quick menu under **Change keys** you can choose which
  controller is player 1 and remap its buttons.
- **F5** quick save, **F8** quick load, **F11** full screen, **F2** switches between picture styles.
- Hold **T** to fast-forward: the game runs up to 4 times faster, as far as your PC can keep up (key and limit can be changed
  in `keys.ini`).
- Twice the resolution: set `PS2_SCALE=2` before starting the game (for a strong graphics card).
- A game that also slows down on a real console (a heavy scene, or a 60 fps patch from *Choose extras*): `PS2_EE_SPEED=200`
  gives its main processor twice the console's time per frame (100 to 400; 100 is the console). It needs a faster PC and can
  upset games that count on the console's timing.
- Widescreen and other patches: in the app, *Choose extras...* looks up PCSX2's community patches for the game when you
  ask it to. On the command line: `port.sh --pnach FILE --pnach-section "Widescreen 16:9"`.
- HD texture packs made for PCSX2 can be used: in the app under **Customize**, then **Choose pack...**. Both renderers read
  `.dds` and `.png` files.
- Parts of a game that the first build did not see are translated while you play and kept for the next start. The first
  time, they can run slowly for a few seconds.

## Your own disc

Everyone uses a disc image of their own disc. This repo contains no game code or data and never will: no disc images,
extracted files, generated C++, built game programs, screenshots, recordings or saves. The generated C++ and the built
programs are translations of the game's own code and belong to the game's owners: keep them on your own machine and do
not share them. Please do not ask for disc images here. There is no decryption or copy-protection code in this repo
(PS2 discs need none).

## How it works

This explains the idea and what happens to a game, without going through the code. The basic design comes from the original
project, [ps2-web-recomp](https://github.com/snuri00/ps2-web-recomp): a translator plus a runtime, and the graphics chip as
programs on the graphics card. Windows, translating during play and most of the compatibility work came later.

### The idea

A PS2 game is machine code for the console's processors. Here the code of the main processor is translated to C++ once,
before you play, and an ordinary compiler turns it into an ordinary program.

Only the main processor works that way. The game still expects a whole PS2 around it, so the program also carries a
*runtime*: C++ code that behaves like the rest of the console. The translated game writes to the graphics chip, starts
transfers and calls the system as it would on a PS2, and the runtime answers.

```mermaid
flowchart LR
    subgraph once["Once per game: the build"]
        disc["Your disc image"] --> tr["Translator: game code to C++"]
        tr --> cc["C++ compiler"]
        cc --> game["A program of its own"]
        game -.->|"test runs find missed code"| tr
    end
    subgraph play["While you play"]
        ee["Main processor: the translated game"] -->|"3D data"| vu["Vector units"]
        vu -->|"shapes"| gs["Graphics chip: programs on your graphics card"]
        ee <-->|"requests"| iop["Second processor: sound, disc, pads, memory card"]
    end
    game --> play
```

| Part of the PS2 | Its job | Here |
|---|---|---|
| Emotion Engine (EE), the main processor | runs the game | translated to C++ ahead of time |
| Vector units (VU0, VU1) | small processors for 3D maths, running short programs | programs translated ahead of time where they are known, otherwise interpreted (read and run one instruction at a time) |
| Graphics Synthesizer (GS) | draws shapes into its own 4 MiB of memory | compute programs on your graphics card |
| IOP, the second processor | runs driver programs from the game's disc | interpreted |
| SPU2 and IPU | the sound chip and the film decoder | rebuilt in C++ |
| Kernel (the BIOS system services) | threads, interrupts, starting programs | rebuilt in C++; no BIOS image is used |
| Disc, memory card, pads | | the disc image is read directly, the card is a file, the pads are your keyboard, mouse or controller |

### Building a game

1. **Find the program.** A small text file on the disc names the game's main program, and the build extracts it. Patches
   such as widescreen are applied to it now, because a change to the code has to be in the translation. Gran Turismo 4 needs
   one step written just for it: its program is packed on the disc and is unpacked first.
2. **Find the code.** A program file mixes code and data. The translator starts where the program starts and follows every
   jump and call. Then it looks for what that cannot reach: addresses the code builds, jump tables, and places that look like
   the start of a function. A guess only counts if what is there decodes as code up to a return.
3. **Test runs.** Some code is only reached through addresses the game computes while running. So the build runs the game
   without a window for up to 3,600 frames (a minute of game time), pressing Start and Cross on a timer. When the game jumps
   somewhere with no translation, the run stops and notes the address, and the build translates again. This repeats up to 8
   times, until a run finds nothing new. The same runs record the programs the game sends to its vector units.
4. **Compile.** The generated C++ and the runtime become one program. This is the part that takes several minutes.

### How game code becomes C++

The game's memory is cut into blocks of 16 KiB, and each block with code becomes one C++ function that can be entered at any
place the game may jump to.

- **Registers** are a structure in memory, 128 bits each. An instruction such as an addition becomes one line of C++ on that
  structure, and the compiler optimises the rest.
- **Memory.** The PS2's 32 MiB of RAM is one array, so a normal load or store is a plain array access. Any other address
  (a chip's registers, say) takes a slower route that works out what it means.
- **Delay slots.** On this processor the instruction after a branch still runs before the branch happens. The translator
  moves it into the code of the branch.
- **Calls.** A function call in the game is a C++ function call. Afterwards the caller checks that the game came back where
  it expected. If it did not (a thread switch, say), the C++ calls unwind to a central loop that goes on at the right address.
- **Floating point.** The PS2's rules differ from the PC's: no infinity, different rounding. The runtime does that maths with
  integer arithmetic, so the bits come out the same.
- **Time.** Every instruction counts as one cycle. At the end of a loop the code checks whether its slice of time is used up,
  and if so the runtime does whatever is due.

### Code the build did not see

Games load more code from the disc while they run, sometimes different code into the same memory. No build can have seen
all of it. When the game jumps to code that has no translation, it waits while this happens:

1. The program copies that code out of memory and translates it, with the same translator as the build.
2. A real C++ compiler turns the result into a small library. (So a C++ compiler must be on the PC; the app brings its own.)
3. The library is loaded into the running program, and the game goes on.

That wait is the pause you may see the first time you reach a new place. A larger piece of code is built quickly first,
and a better version is built in the background and takes over. Because memory can change, each translated piece keeps a few
of the original instructions and is only used while those still match what is in memory. Everything is kept on disk, so the
same place does not pause again.

### The kernel and the second processor

There is no BIOS. The system services a game calls (threads, semaphores, interrupt handlers, alarms) are rebuilt in C++. A
game thread is a saved set of registers, and one runs at a time, as on the console.

The game does not talk to the sound chip, pads, memory cards or disc itself. It loads driver programs onto the second
processor, the IOP, and sends them requests. Those drivers come from the game's disc and really run, on an interpreter,
talking to rebuilt hardware. What they expect from the IOP's own system (threads, timers, files) is rebuilt in C++, and a few
services such as disc reads and module loading are answered directly.

### The vector units

These two small processors do the 3D maths. VU1 takes the game's 3D data, transforms it and sends finished shapes to the
graphics chip. Games upload the programs for them while running.

The test runs record every program a game uploads, and each one is translated to C++ that uses the PC's SIMD instructions
(one instruction working on several numbers). The console's exact rules for rounding and flags stay in, and how long an
instruction has to wait for an earlier result is worked out at translation time, so nothing has to simulate that while the
game runs. While playing, a program is recognised by a fingerprint of its code. If it is known, the compiled version runs.
If not, the interpreter runs it, and an unknown VU1 program is compiled in the background and switched in.

### The graphics chip

This part is about my own renderer; the other one is PCSX2's (see [*Two ways to draw*](#two-ways-to-draw)).

This is where most of the time goes. The GS keeps pictures and textures in the same 4 MiB of memory, in a scrambled layout of
its own (pixels are not stored row by row), and games rely on that: they draw into memory and then read the same memory as a
texture. So here that memory is one big buffer on your graphics card, in the console's own layout, and all drawing is done by
compute programs, general programs that run on the graphics card:

1. Shapes are collected into batches.
2. The screen is cut into tiles of 8 by 8 pixels, and each tile gets a list of the shapes that touch it, in drawing order.
3. One thread per pixel walks its tile's list in order and does what the chip does for each shape that covers it: texture
   lookup, alpha test, depth test, blending, writing the result.

Each pixel is handled by one thread, so the order stays right without any locking. When a batch reads memory it also writes
(glow and blur effects do this), it reads a copy made first.

The picture you see is read from that memory by another compute program, which works like the console's display circuit, and
is then scaled to your window. The picture styles (F2) only touch that last step. At twice the resolution each PS2 pixel is
stored as 4 samples, at three times as 9. There is also a version of the same drawing in plain C++, used for checking and when
no graphics API can be opened.

The gain is exactness: the program controls every bit of memory and every step of the arithmetic. The cost is that every pixel
goes through a general-purpose program, with the scrambled address worked out before each read and write. That is the main
reason it is slower than PCSX2's renderer.

**An experimental second way to draw, for contributors.** There is also a path that hands the plain shapes to the graphics card's
own triangle hardware, the way PC games draw, while the compute programs keep everything it cannot do. It is off by default
(`PS2_GPU_HW=1` turns it on) because today it is slower than the compute programs and runs out of memory in some scenes. The top of
`runtime/src/gs/gpu/hwdraw.cpp` explains how it works, what is known to be wrong and the first fix to try. If you want to help the
PS2's graphics run as fast as in PCSX2, this is the place to start.

### Keeping everything in time

On a real PS2 all of this runs side by side. Here everything follows one clock, the main processor's 294.912 MHz, and a list
of what is due next: the next TV picture, a timer, the end of a disc read. The game runs until the next event is due, then the
runtime handles it. The IOP runs at 1/8 of that clock and catches up whenever it needs to, and the sound chip makes 48,000
samples per second of game time.

Your PC runs three main threads, joined by queues:

- **The emulation thread:** the game, the kernel, the IOP and the sound chip.
- **The vector-unit thread:** VU1 and its data.
- **The window thread:** the graphics chip's work, the window, keyboard, mouse and controllers.

The game may run up to two pictures ahead of the drawing. The sound device sets the pace: the game waits when more than about
80 ms of sound is queued. Input is taken once per frame, so the same input gives the same game, however fast your PC is.

### Two players over the network (experimental)

Two people can play the same game together, each at their own PC. The host has controller 1, the other player controller 2.
Both PCs run the whole game and only send each other the button presses. A press counts a few frames later, for both of you,
so both games always get the same buttons at the same time.

So far I have only tested it with two copies of a game on one PC and with a delay put in on purpose, not yet in a real game over
the Internet. If you try that, please tell me how it went.

It is off by default, and the app has no switch for it yet: you have to build the runner yourself with `-DPS2_NETPLAY=ON`,
which also downloads [librats](https://github.com/librats/librats), the network library. Both players need the same build,
disc, settings and memory card. Both need the same renderer too.

You can connect to a friend by address; nothing is made public then. Or you put your game into a public list (**F1 → Active
netplay sessions**). The list shows no IP addresses: only you and the player who joins see each other's, and the game asks you
both first. Whoever finds your game there can join. With some routers this does not work; then you can still connect by address.

The slower the connection, the later your buttons count, from 33 up to 133 ms. In my test two copies of God of War II kept
full speed, also with a ping of 160 ms. The [netplay guide](docs/netplay.md) says how to set it up. Thanks to
[Zero3K20](https://github.com/Zero3K20), who wrote it.

### Sound and films

The sound chip has two cores of 24 voices each. A voice decodes compressed samples and applies its volume curve and pitch, and
the cores mix the voices and add reverb. If the game runs slower than real time, the sound would be chopped, so it is played
slower at the same pitch instead, down to a fifth of its speed. At full speed it passes through untouched. Films use the
console's MPEG-2 decoder, which is rebuilt too: the game sends it the stream and gets pictures back.

### Saves and checks

A quick save is the whole machine in one file: memory, registers, all the chips. The game's own saves go to a memory card file,
which is written through a temporary file that is forced to the disk before it takes the old one's place, so it is always a whole
card. Before the card file is replaced, a copy of it goes to `<card>.backups\` (once per run, then at most every 15 minutes; the
newest 10 are kept). The card is checked when the game starts (the error-check bytes of every page): a damaged one is put aside as
`<card>.damaged-<time>.ps2` and the newest good copy takes its place. Only one run at a time can use a card file.

Every window run records the pad and, every 15 frames, a fingerprint of the machine. Playing that recording again without a
window shows whether the game goes exactly the same way, and where it first differs. That, and comparing the whole machine and
the pictures before and after a change, is how a fix is checked against games that already work. The free
[ps2autotests](https://github.com/unknownbrackets/ps2autotests) programs give a second check: 54 of 55 print exactly what a real
console prints. GitHub builds every change on Linux and macOS; Windows I build and test on my own PCs.

### What it stands on

Drawing goes through [wgpu-native](https://github.com/gfx-rs/wgpu-native) (WebGPU), which uses Direct3D 12 or Vulkan, and Metal
on a Mac. The second renderer is the graphics part of [PCSX2](https://github.com/PCSX2/pcsx2). SDL2 gives the window, the input and the sound device. On Windows it is built with llvm-mingw (clang) instead of Visual
Studio, because the code uses clang's vector features and llvm-mingw is a plain zip that the app can download by itself. The app
runs the same build steps as the command line.

### What it does not do

- **Speed.** With my own renderer it is slower than PCSX2 in every scene I measured, mostly because of the graphics chip's programs.
- **Exact timing.** One cycle per instruction, with no caches and no memory delays. Transfers, vector programs and drawing take no
  game time at all. A game that races two processors against each other or measures such things can go wrong.
- **Exact pictures.** The drawing follows the chip's rules as far as they are known and tested, but wrong pictures happen.
- **Faults.** There is no memory protection or fault handling like on the console. A game that depends on it does not work.
- **Patches written into memory while the game runs** have no effect on translated code.
- **Some hardware.** There is nothing yet for the network adapter, light guns or the camera. The only USB device is the
  SingStar microphone converter. Choose the microphones in the game's menu (F1, *Sound*); they stay off unless you do. A player
  sang with the original SingStar microphones on Linux; others are not checked yet.
- **Most games** have not been tried. A game is only known to work if somebody played it (see [*What runs*](#what-runs)).

## Credits and license

The recompiler and the runtime started as [ps2-web-recomp](https://github.com/snuri00/ps2-web-recomp) by Samir Nuri,
which also runs on macOS and in the browser; its README explains how the recompiler and the runtime work.

GPL-3.0-or-later since v0.1.0, because the graphics code comes from PCSX2. Older versions stay MIT. If you only play, nothing
changes for you. If you share a changed version or a program that contains this code, it has to be GPL too, with its source.

See [LICENSE](LICENSE) and [NOTICE.txt](NOTICE.txt). The original copyright is Samir Nuri's, and his MIT license is in
[LICENSE-MIT.txt](LICENSE-MIT.txt). The graphics part in `pcsx2-gs` is by the PCSX2 Dev Team. The VLC
tables of the MPEG decoder are adapted from [Play!](https://github.com/jpd002/Play-) (BSD 2-clause, notice in
`runtime/src/ipu/NOTICE`). wgpu-native, SDL2 and the build tools are downloaded from their own release pages, not shipped.
PCSX2's patch files are downloaded to your PC when you ask for them, not shipped.

I wrote much of the code with the help of an AI coding assistant (Claude Code) and checked it with the test suite and my
own discs.

PlayStation and PS2 are trademarks of Sony Interactive Entertainment. All game names are trademarks of their owners. This
project is not affiliated with or endorsed by Sony or any game publisher.

### Native window title

Launchers can set `PS2_WINDOW_TITLE` to a game's display name. For example:

```sh
PS2_WINDOW_TITLE="My Game" ./ps2run game.elf --window
```

The name stays first in the window title, followed by any temporary key/save notice and the runtime's speed statistics.
Leaving the variable unset or empty keeps the default title. The RAM statistic is the process's current resident memory;
on macOS it is read through Mach rather than Linux's `/proc`.

### GPU readback diagnostics

Set `PS2_READBACK_LOG=1` before launching to report CPU-visible waits for GPU memory:

```sh
PS2_READBACK_LOG=1 ./ps2run game.elf --window
```

Synchronous `[readback]` lines show the emulation frame, byte count, `encode/submit`
(command encoding/submission and callback preparation), `map-wait` (mapping request
and wait for its callback), and `copy` (mapped-range access, CPU copy and unmap),
all in milliseconds. Asynchronous lines show the frame, transfer serial, byte
count and the time spent waiting when the transfer is finished; they do not
measure the transfer's full lifetime or its final CPU copy.

These are wall-clock intervals, including driver and GPU queue waits, not GPU
timestamp measurements. The frame identifies when the log is emitted, which may
be ahead of the rendering thread. Only reads with a measured wait/encoding
interval of at least 10 ms are reported: the first 20, then every 100th slow read
across both paths. With the variable unset, no readback timers or lines are added.

### Texture dumping and overrides

Set `PS2_TEX_DUMP=<folder>` (or `PS2_TEX_DUMP=1` for `tex_dump/`) to write each texture the first time it is drawn as `<key>.png` alongside a `textures_index.tsv` manifest:

```sh
PS2_TEX_DUMP=tex_dump ./ps2run game.elf --window
PS2_TEX_OVERRIDES=tex_dump ./ps2run game.elf --window
```

Set `PS2_TEX_OVERRIDES=<folder>` (or `PS2_TEX_OVERRIDE_DIR=<folder>`) to load modified `.png` files from that folder at 1x, 2x, 4x, or 8x resolution. Only files whose size or modification time differs from the `textures_index.tsv` baseline are loaded; set `PS2_TEX_HOT_RELOAD=1` to poll tracked files every 120 frames while the game runs. Screen copies and dynamic text pages are runtime snapshots that should not be edited.

Set `PS2_TEX_ASYNC=1` as well to load these files in the background. The game then does not stop while a new scene's pictures are read; its own texture shows for the moment until each one is ready. Useful for large folders at 4x and more. Texture packs in PCSX2's format are not affected.


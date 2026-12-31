# Changelog

What changed in each release of Diablo III Recomp (Windows). The newest is at the top.

## v1.12.5 (2026-12-31)
Settings that broke something in certain combinations, found by testing many of them together.

- **Keep Heroes Across Seasons no longer hangs on the loading screen.** With an Offline Season and a seasonal hero of an older
  season, the loading screen never ended. The hero now loads, with the season's own stash and Paragon levels. The hero's
  normal stash and Paragon are not touched. Paragon points the hero had already spent count again from the season's first
  Paragon level on.
- **Socket Any Gem Anywhere can be turned off again safely.** A gem in an item where it normally doesn't belong was taken out
  of that item the next time the hero loaded. It now stays in its socket. With the setting on, an item without a free socket
  also no longer counts as having one.
- **Auto Pickup leaves alone what you drop.** An item you dropped yourself jumped back into the bag as soon as you moved. It
  now stays on the ground, and you can still pick it up by hand.
- Gold Multiplier and Materials Multiplier only count what you really pick up or earn, not what a hero gets back from its
  save or from a trade. (A precaution: no save in the tests was affected.)

- Also has everything in v1.12.4 below.

## v1.12.4 (2026-12-30)
God Mode right after loading.

- **God Mode works as soon as the hero is in the game.** It was only given when an area was set up, and at the start of a
  game that happens before the hero is there. So the hero could be hurt until you entered another area. A player who joined
  a co-op game later had the same problem. (#78)
- Three more settings waited for the second area in the same way: the bigger stash, Unlock All Cosmetics and the amiibo
  Portal item. They now work from the first area as well.

- Also has everything in v1.12.3 below.

## v1.12.3 (2026-12-30)
The memory that kept growing in long sessions.

- **Memory leak fixed:** each new area brings its own shaders, and the game kept a list of the vertex and pixel shader pairs
  it had drawn with. The list had room for 4096 pairs. In a long session (about 25 minutes in the report) it was full, and
  from then on every use of a newer pair took a little memory that was never given back: about 4 GB an hour at 120 fps,
  even standing still. The list is gone, nothing is taken per draw any more. (#77)
- Two more lists (shader programs and pipelines) had a fixed size too. The game would have frozen had one ever filled up.
  They now grow when needed.

- Also has everything in v1.12.2 below.

## v1.12.2 (2026-12-25)
Walking off after coming back through a town portal.

- **Back from town through your portal,** a Crusader was stuck for about a second: the hero walked on the spot and was pulled
  back again and again until the arrival animation had ended (it is almost twice as long as the other classes'). You can
  now walk away as soon as the hero appears. The other classes could be held back for a moment too; that is gone as well.
  (#76)

- Also has everything in v1.12.1 below.

## v1.12.1 (2026-12-24)
Scrolling in the Custom Settings menu.

- **Holding Up or Down in Custom Settings** went through the rows far too fast (up to 25 a second), skipped rows, and the
  scroll sound stopped after the first ones. It now goes through 8 rows a second, one after another, each with its sound.
  Holding Left or Right on a value is as fast as before.

- Also has everything in v1.12.0 below.

## v1.12.0 (2026-12-24)
Diablo III Recomp can now be installed and started from RecompLauncher. Started by itself, it works as before.

- **RecompLauncher support:** [RecompLauncher](https://recomplauncher.com) asks for your base game NSP, your update 2.7.7
  NSP, your prod.keys and (optional) DLC and voice pack NSPs, sets the game up without a window and starts it. Display
  mode, frame rate, camera zoom-out and Show FPS can be changed in the launcher too. Added by Xarishark. (#55)
- **Started from RecompLauncher,** the game keeps everything (the unpacked game, saves, settings, logs) in the launcher's
  own folder for it (`recompdata`) instead of `data`. If you already play without the launcher, the launcher sets the game
  up again in its folder; copy your saves over from `data\save` to keep your heroes there.
- **DLC NSPs without a ticket** are now also recognised by the setup when their name has the ID without brackets
  (`01001B300B9BF064.nsp`).

- Also has everything in v1.11.1 below.

## v1.11.1 (2026-12-24)
Two fixes for lost gear and a crash: the Equip In Any Slot cheat, and items with more gems than sockets.

- **Cheats > Equip In Any Slot** emptied the hero: with it on, the game refused every saved item when the hero loaded.
  What didn't fit into the backpack was deleted, and the next save made that permanent. Your gear, backpack and stash
  now load as they were saved. Gear a save editor put in an unusual slot stays there, with the cheat on or off. If you
  lost items to this, load a backup from before you turned the cheat on. (#72)
- **More gems than sockets:** a weapon with 4 gems, made in a save editor, stopped the game right after loading the hero.
  Now the hero loads and a gem without a socket goes to the backpack. If another saved item belongs in that place, the
  item stays and the extra gem is removed. (#71)
- **Save editor (D3 Studio Recomp v0.4.10):** an item can have 3 sockets and 3 gems at most, and a 4th gem is refused with
  a message. Its source code is now in `source/save_editor`. (#71)

- Also has everything in v1.11.0 below.

## v1.11.0 (2026-12-23)
A slider for the size the game is drawn at, in steps of 5%.

- **Video > Resolution scale** (100% by default, as before): 50% to 150% of the Internal resolution above it. Under 100%
  is faster and softer, for weaker PCs. Over 100% has smoother edges and needs a stronger graphics card. The menu shows
  the size it comes to. It applies right away, a moment after you stop moving it. It never goes under 540 lines (text
  is hard to read below that) or over 8K. (#70)

- Also has everything in v1.10.2 below.

## v1.10.2 (2026-12-23)
Two fixes: thin dark lines on the ground with ambient occlusion, and the bumpers in menus under an achievement banner.

- **Ambient occlusion:** where two pieces of ground meet with a tiny step in height, the shading drew a thin dark line
  that flickered as you moved (seen in the Weeping Hollow). Steps that small no longer count as walls. The shading
  around walls, objects, heroes and monsters stays. (#67)
- **Achievement banner:** while the banner was on the screen, the right bumper stopped changing tabs in the inventory
  and other menus, because the controls had switched to the ones for play. Now an open menu keeps its controls. (#70)

- Also has everything in v1.10.1 below.

## v1.10.1 (2026-12-20)
A light push of the stick makes the hero walk slowly instead of stuttering on the spot.

- **Slow walk:** between about a quarter and half of the stick's range the game only turned the hero and stopped him
  again every frame, which looked like a stutter. Now a light push is a slow, steady walk. Past halfway nothing changes.
  Controls > "Walk on a light tilt" (on by default) turns it off.

- Also has everything in v1.10.0 below.

## v1.10.0 (2026-12-17)
A switch for playing alone when the game sees a second controller that isn't there.

- **Multiplayer > Extra controllers join as players 2-4** (on by default, as before). Turn it off to play alone:
  then every controller is yours and the last one you press plays. Use it if pressing a button asks player 2 to make
  a hero while you only have one controller. That happens when Windows shows one controller twice: programs such as
  DS4Windows, DSX or Steam Input add a virtual copy, or the controller is connected by USB and Bluetooth at once. On a
  handheld PC (ROG Ally, Legion Go) the built-in controls count as a controller too. Applies right away.

- Also has everything in v1.9.0 below.

## v1.9.0 (2026-12-15)
The Darkening of Tristram, the January event with the first Diablo's dungeon, open all year.

- **Gameplay > Darkening of Tristram Event** (off by default, applies after a restart): the game only opens this event
  from January 4 to 31, by your PC's date. With this on it is always open. In Adventure Mode, go to The Old Ruins in
  Act I: the portal to Tristram is by the fountain. Its dungeon has 16 levels. The story campaign is not changed.
  Darkening of Tristram Look (under Video) is a separate switch: it only changes the picture. (#64)

- Also has everything in v1.8.0 below.

## v1.8.0 (2026-12-14)
LAN play over a VPN, Nephalem Glory for clones and pets, and a cheat that keeps temporary pets.

- **LAN play over a VPN:** Multiplayer > "LAN play over a VPN" (off by default) also accepts PCs on a VPN virtual
  LAN: Radmin VPN, Hamachi or Tailscale (addresses starting with 26., 25. or 100.). Before, LAN play only accepted
  home-network addresses, so friends on Radmin VPN never saw each other. Turn it on on every PC; if the other PC
  doesn't show up, put its VPN address in LAN addresses. (#63)
- **Nephalem Glory for clones and pets:** Gameplay > "Nephalem Glory For Clones And Pets" (off by default). On
  consoles some clones and pets miss your Nephalem Glory double damage, for example the Monk's Rabid Strike clone
  and the Witch Doctor's Phantasm spirits. With this on they get your bonus, as on PC. (#62)
- **Cheats > Temporary Pets Stay:** pets that vanish when the game's summon timer runs out stay until they are
  killed (at most 30 past their time at once). Some skills remove their own pets (for example the Wizard's Hydra):
  those still go. (#64)
- After updating, the first start builds the game code again, once (only the changed part: quick).

- Also has everything in v1.7.1 below.

## v1.7.1 (2026-12-13)
Fixes the controls with new heroes, and identifying now takes the same time at every frame rate.

- **Controls with a new hero:** in Act I's first areas the port took play for an open menu. The mouse's left click
  pressed A (attacking or talking instead of walking), also with Controls > Mouse set to "Menus only", and the
  keyboard stick turned at the menus' slow speed. Drinking a potion fixed it for a few seconds. Fixed. (#61)
- **Identifying:** the game counts the identify bar in frames (150), so it took 5 s at 30 fps and 1.25 s at 120 fps.
  It now takes 2.5 s (as at 60 fps) at every frame rate; the legendary gem upgrade bar too. Instant Crafting still
  makes it instant. (#61)
- After updating, the first start builds the game code again, once (only the changed part: quick).

- Also has everything in v1.7.0 below.

## v1.7.0 (2026-12-13)
The keyboard steps through the equipment wheel at merchants, the blacksmith, the Mystic and the stash too.

- **Keyboard at merchants, the blacksmith, the Mystic and the stash:** the stick keys now step through the wheel of
  item slots there the same way as in the inventory: Right / Left = the next slot clockwise / counterclockwise,
  Up / Down = the slot across. Inside an item list they scroll the list as before. Controls > "Keyboard steps
  through equipment wheel" turns it on or off for all of them. (#60)

- Also has everything in v1.6.1 below.

## v1.6.1 (2026-12-13)
Looks from promotions and DLC stay on with Unlock All Cosmetics.

- **Fixed: a look like the Wanderer's Cowl vanished from your item after quitting.** Without the matching DLC or
  promotion installed, the game takes back those packs' items, looks, wings and pets every time a hero is loaded
  (the BlizzConline Wanderer set, the Prime Evil Collection, the D2R / D4 pre-order items). Unlock All Cosmetics
  learned them again each start, but a look you had put on an item was already gone. With Cheats > Unlock All
  Cosmetics on, the game no longer takes anything back. Without the cheat nothing changes. (#59)

- After updating, the first start builds the game code again, once (only the changed part: quick).
- Also has everything in v1.6.0 below.

## v1.6.0 (2026-12-10)
Damage Multiplier.

- **Cheats > Damage Multiplier** (Normal, x2 ... x10,000): damage that monsters, elites, bosses and breakable
  objects take is multiplied, whoever hits them: you, your pets and your followers. Damage you and your allies take
  stays the game's own. Applies after a restart. (#58)

- After updating, the first start builds the game code again, once (only the changed part: quick).
- Also has everything in v1.5.2 below.

## v1.5.2 (2026-12-09)
Faster 6K and 8K edge smoothing.

- **At 6K and 8K (and any size drawn larger than your screen), the picture is first scaled down to your screen and
  then smoothed (SMAA).** It used to smooth the full 8K picture: four times the pixels on a 4K screen, for the same
  result, since the scaling already smooths the edges. Colours and sharpness are unchanged.

- No game code rebuild after updating.
- Also has everything in v1.5.1 below.

## v1.5.1 (2026-12-09)
Smoother at 6K and 8K.

Fixes
- **6K and 8K run much faster with Ambient occlusion on.** The shading was worked out over every drawn pixel: at 8K
  (33 million pixels) it took more than half of each frame, 7.6 ms of 13.7 on an RTX 5080. It is now worked out at
  1512 lines at most (2688x1512 at 16:9) and stretched smoothly over the bigger picture: 1.3 ms, and it looks
  the same. (Corrected: this also applies at 4K on fast graphics cards, which draw the full 3840x2160 there; it
  looks the same and is faster.)
- The settings window's title says **Custom Settings** (opened from the game's PC Settings entry or F1), so it isn't
  mixed up with the game's own Options.

- No game code rebuild after updating.
- Also has everything in v1.5.0 below.

## v1.5.0 (2026-12-09)
Settings in order, Seasonal Rebirth, and the target outline at high resolutions.

Fixes
- **The outline on the thing you target is back.** The red outline on the monster you target (and the blue one on
  people and objects) was almost invisible at 4K and thinner than it should be at lower resolutions: our fix for the
  thin white line around the hero also covered it. That fix now applies only to the hero's see-through glow; the
  white line stays gone.
- Windows now shows the game as "Diablo III Recomp" (the firewall question for LAN play said "lasrecomp"; also Task
  Manager and the file's Properties).

Settings in order (PC Settings)
- **Video** has only picture settings. The picture switches that were under Mods > Comfort (Hide HUD, Hide Target
  Health Bar, No Target Glow On Monsters, No Red Outline On Monsters, Darkening of Tristram Look) are in Video >
  Interface And Look.
- **Gameplay** (new; the first half of the old Mods tab): Offline Season, season buffs and events, Seasonal Rebirth,
  Comfort (No Achievement Pop-ups, Quiet Start, Pick Up Legendaries Automatically), amiibo Portal.
- **Cheats** (new; the rest of the old Mods tab): the cheats, speeds, Item Drop Level, multipliers, Bigger Stash,
  Legendary Drops.
- **Multiplayer** (new): **Profile name** (the name under P1 on the main menu; was Video > Player > Player name),
  Players 2-4 save, LAN play and LAN addresses (were under Video).
- Nothing you set changes: only where it is shown.

New
- Gameplay > **Seasonal Rebirth** (needs an Offline Season): Rebirth on the hero select screen works offline. The
  hero starts again at level 1 as a seasonal hero (its old level does not come back) and its gear goes to the town
  mailbox's Season Cache, where a non-seasonal hero can move it to the stash or the bag. With this switch on, nothing
  in the Season Cache is ever removed, whatever expiry date it shows (the game would delete it after 30 days). To end
  the season, pick a higher Offline Season: the hero becomes a normal hero again. Back up your saves first. (#52)

- After updating, the first start builds the game code again, once (only the changed part: quick).
- Also has everything in v1.4.0 below.

## v1.4.0 (2026-12-08)
Many new options, several of them ideas from NSD3Recomp (written as our own code). Everything new is off or unchanged
by default: the game plays as before until you turn something on.

Fixes
- **120 fps: no more double image on moving characters.** At 120 fps characters moved a whole step on one frame and
  not at all on the next while the camera moved smoothly (the "ghosting"). They now move evenly every frame. 120 fps
  is no longer called experimental.
- **Couch co-op: players 2-4 have their own saves.** Every extra player used to sign in as player 1: they chose from
  player 1's heroes and both wrote player 1's save (the stash, gold and Paragon of whoever saved last won). Now each
  extra player has their own heroes, stash and Paragon. PC Settings > Video > Player > "Players 2-4 save": Their own
  saves (default) / Player 1's heroes (the old way) / Guests (nothing saved).
- The game's visibility checks get real answers from the graphics card (they always said "hidden" before).
- A shader translation bug fixed (it broke the Darkening of Tristram look; nothing else used it).
- When the game stops with an error, the message offers to open a ready-made GitHub bug report in your browser
  (version, system, graphics card and the error lines, your user name taken out; nothing is sent until you press
  Submit there).

New in PC Settings > Video
- **PS4 textures**: sharper textures (many twice the Switch's size) made from your own PS4 copy of the game. "Convert
  PS4 textures" asks for the folder with Act1.cpk ... Act5.cpk, ClientCommon.cpk and the update's Patch*.cpk files
  (about 12 GB) and converts them on your PC (about 3 GB, a minute or two). Nothing is shared or uploaded. Textures
  the PS4 copy doesn't have stay the Switch's.
- **Aspect ratio: Fill window**: ultrawide screens (21:9, 32:9) show more of the world at the sides, nothing
  stretched, the HUD at the screen edges. (#8)
- **Texture detail** (Normal / Sharper / Sharpest), **Sharper shadows** (2048 shadow map), **Full effects in co-op**
  (the game lowers effects when a second player joins; this keeps them).
- **Picture look** (Vivid, Gritty, Black and white, Sepia, Warm, Cold, Bleached), **Distance haze**, **Outlines**,
  **Dark corners**, **Film grain**.
- **Text size** (Normal / Larger / Largest).
- **LAN play (home network)** (Video > Player): the game's own Local Communication mode between PCs on your home
  network. Host: main menu > Network Settings > Local Communication, then start your game. Join: in your game open
  the pause menu, press R (View Players Nearby), pick the host, Join Party, then Enter Game. Seasonal heroes play only
  with seasonal heroes (the game's own rule). Windows asks to allow the game through its firewall: allow it for
  Private networks. Tested with two copies on one PC; between two PCs it is not tested yet - please report how it
  goes.

New in PC Settings > Controls
- **Mouse**: Off / Menus only / Menus and play (walk toward the pointer with the left button, attack toward it with
  the right; click menus).
- **Stick dead zone** and **Stick sensitivity**.

New in PC Settings > Mods
- Comfort: No Achievement Pop-ups, Hide HUD, Hide Target Health Bar, Quiet Start, No Target Glow On Monsters,
  No Red Outline On Monsters, Pick Up Legendaries Automatically, Darkening of Tristram Look.
- Cheats: No Torment-Only Drops Limit, Permanent Nephalem Glory, Item Drop Level.

Speed
- Fewer shader stutters: shaders are prepared while the game loads them, from a list of Diablo III's shaders that
  now comes with the game. In a first start with empty caches the game waited 0.35 s in all for shaders instead of
  7.5 s.

- After updating, the first start builds the game code again, once (only the changed part: quick).
- Also has everything in v1.3.27 below.

## v1.3.27 (2026-12-05)
- **Challenge and Reward popups show their picture and text again with the Fast Gem Upgrades cheat on.** Since
  v1.3.18 that cheat ended every one-time animation of the interface at once, so the popups at the bottom of the
  screen (Challenge done, Reward unlocked: sigils, shapes, accents...) only showed the empty gold frame. Now only the
  gem upgrade window's animations are sped up; every other animation runs as usual. (#50)
- New: PC Settings > Video > Camera zoom-out (100-140%): moves the camera back to show more around the hero, at the
  same angle; the interface keeps its size. 100% is the Switch's camera, about 120% is as far as the PC version's.
  Works at once, no restart. (#49)
- After updating, the first start builds the game code again, once (only the changed part: quick).
- Also has everything in v1.3.26 below.

## v1.3.26 (2026-12-04)
- **Memory no longer climbs during long sessions.** Diablo III hands memory back all the time, but those pages stayed
  with the game, so its RAM use grew by about 1 GB every half hour of rifts until a PC with 8-16 GB ran out (the
  crash in #47). Memory the game hands back now goes back to Windows. In a 40-minute rift test the game grew by
  0.2 GB instead of 0.8 GB (what is left is the game filling its own asset cache, which has a limit).
- **Autosave every 5 minutes.** The game itself only saves when you enter a new area and when you quit, so a crash,
  a closed process or a power cut lost everything since then (#47 lost 5-10 minutes). It now also saves every 5
  minutes of play (the same save the game makes itself, takes about 1 ms).
- **Shutting down, restarting or signing out of Windows with the game open now saves first.** Before, Windows closed
  the game without a save, and everything since the last new area (skills, items, artisans) was lost.
- **PC Settings changes are kept when you close the game with the menu still open.** They were only saved when the
  menu closed. larecomp.ini is also written so that a crash in the middle of saving can no longer leave it empty.
- lasrecomp.log no longer fills with the game's once-a-second microphone check (about 25,000 lines in 2 hours).
- No game code rebuild: updating is quick.
- Also has everything in v1.3.25 below.

## v1.3.25 (2026-12-04)
- Fixed a crash when the PC's memory runs out after a long session (seen after almost 2 hours of farming a goblin
  Vision with hundreds of items): the graphics thread used a memory request that had failed. It now skips that
  step and writes "OUT OF MEMORY" in lasrecomp.log, with how much memory the game and the whole PC were using. (#47)
- lasrecomp.log now notes the game's and the PC's memory use every 10 minutes, so a long session's log shows what
  grew.
- No game code rebuild: updating is quick.
- Also has everything in v1.3.24 below.

## v1.3.24 (2026-12-04)
- New: **PC Settings > Video > Ambient Occlusion** (Off / Low / High, off by default). Adds soft shadows where
  things meet: along the bottom of walls, in corners, around rocks, under characters. The Switch version draws no
  ambient occlusion of its own, so this is added on top of the world, before fire, spells and glows are drawn (they
  don't get darker). It uses the GTAO shaders from the SanctuaryPort project (GPL-2.0). Low: lighter, tighter
  shadows. High: darker, wider. Costs some speed. (#40)
- No game code rebuild: updating is quick.
- Also has everything in v1.3.23 below.

## v1.3.23 (2026-12-04)
- **amiibo Portal item no longer comes back.** Since v1.3.16 a hero without an amiibo Portal item gets one, but the
  check only looked in the bag. A portal kept in the stash wasn't seen, so a new one was added at every start. The
  check now also looks in the stash and on the hero. Extra copies you already have can be dropped or kept. (#46)
- No game code rebuild: updating is quick.
- Also has everything in v1.3.22 below.

## v1.3.22 (2026-12-03)
- Mods: **Transmog Ethereal Items** now really works. Ethereal items carry a second "no transmog" mark that the
  Mystic also checks, so their look list stayed empty. With the mod on, an ethereal weapon such as Bartuc's
  Cut-Throat now lists looks at the Mystic and can take one. (#40)
- **Skill button names on the Skills page** now match the HUD. With an Xbox or PlayStation controller, the ring of
  skills named the triggers and bumpers the menu way (a skill on the right bumper showed "LT"), while the HUD named the
  button that really uses it in play ("RB"). The ring now shows the button used in play too. (#44)
- **After updating, the first start builds the game code again, once** (only the changed part: quick).
- Also has everything in v1.3.21 below.

## v1.3.21 (2026-12-03)
- **Linux / Steam Deck (Proton) with an Intel GPU:** the game now runs with the same graphics setup as on Intel GPUs on
  Windows, where the white patches over the ground never showed: game memory goes to the GPU in small pieces, the
  same depth format, and no page write tracking over memory the Linux driver imported (as the Linux build does).
  Other GPUs under Proton (not NVIDIA) also skip that tracking now. (#37)
- No game code rebuild: updating is quick.
- Also has everything in v1.3.20 below.

## v1.3.20 (2026-12-03)
- **Closing the game no longer loses progress.** The game saves when your hero enters a new area and when you quit to
  the main menu. Closing the window (or PC Settings > Quit to Desktop, Quit to Title Screen, Restart Game) ended it at
  once, so anything since the last new area was lost, like training the Blacksmith or the Mystic. Now the game first
  saves, the same way its own Quit does (takes a moment). (#43)
- **Linux / Steam Deck (Proton):** building the game code no longer stops with "manifest_create Unexpected" on some
  Proton versions. Under Wine / Proton the build now skips the zig compiler's cache step that fails there. (#37)
- If the game started itself a second time at start (rare), closing it now closes that copy too, instead of leaving it
  running in the background.
- **After updating, the first start builds the game code again, once** (only the changed part: quick).
- Also has everything in v1.3.19 below.

## v1.3.19 (2026-12-03)
- Mods: **Transmog Any Hand Look** - everything held in the hands (one- and two-handed weapons, shields, off-hands,
  quivers) shares one pool of looks at the Mystic: a shield can look like a sword, a dagger like an axe. (#40)
- Mods: **Transmog Ethereal Items** - ethereal items can take other looks at the Mystic and give theirs, like any
  legendary. (#40)
- Mods: **Unlock All Cosmetics** now also learns every transmog look.
- **After updating, the first start builds the game code again, once** (only the changed part: quick).
- Also has everything in v1.3.18 below.

## v1.3.18 (2026-12-03)
- Mods: **Fast Gem Upgrades** no longer leaves the skill buttons' A / X / Y / B / RB / RT letters dark after you change
  a skill. The cheat sped up every menu animation, not only the gem upgrade, and animations longer than a second got
  stuck halfway. Now they finish at once. (#41)
- **After updating, the first start builds the game code again, once** (only the changed part: quick).
- Also has everything in v1.3.17 below.

## v1.3.17 (2026-12-02)
- **PC Settings > Quit:** "Quit to Desktop" is back right under "Quit to Title Screen", and "Restart Game" is now last.
  Restart Game had taken Quit to Desktop's old place, so quitting the usual way started the game again. (#39)
- The log now notes which button prompt style the game's prompt pictures were drawn in, and when they stop being
  redrawn (to track down skill buttons losing their prompts, #39).
- No game code rebuild: updating is quick.
- Also has everything in v1.3.16 below.

## v1.3.16 (2026-12-02)
- **amiibo Portal for every hero:** the game only takes an amiibo through the "amiibo Portal" item, and heroes from
  some saves (for example ones brought over from a Switch) had none. Now a hero without one gets it in the bag (third
  bag tab) when you start playing, as long as PC Settings > Mods > amiibo Portal isn't Off. Use it in town and the
  Loot Goblin opens the portal to The Vault. (#38)
- No game code rebuild: updating is quick.
- Also has everything in v1.3.15 below.

## v1.3.15 (2026-12-01)
- Mods: **Free Kanai's Cube** - Augment Ancient Item works with fewer than 3 gems again. Gems picked up with the
  Legendary Drops "Ancient" / "Primal" modes before v1.3.8 were marked as ancient themselves, so the cube took the gem
  as the item to augment and said "Conversion failed". Now the first ancient item in the cube is the one augmented. (#31)
- Fixed (v1.3.14): with Free Kanai's Cube on, after a transmute the cube window could hang with no buttons (B did
  nothing). (#31)
- **After updating, the first start builds the game code again, once** (only the changed parts: quick).
- Also has everything in v1.3.14 below.

## v1.3.14 (2026-12-01)
- **Japanese voice pack:** the game knows 20 voice languages, not the 15 the voice pack support looked for. Japanese
  (and Turkish, Polish, Portuguese (Portugal) and one more Chinese, "ztCN") voice packs are now found, used and
  offered in PC Settings > Audio > Voice language. A pack in a language that still isn't known is named in the log. (#36)
- DLC files without a ticket inside (some dumps have none) are now recognized by the add-on ID in their file name.
- Mods: with **Free Kanai's Cube** on, the log notes each cube item's stack size when you transmute (to track down a
  rare "Conversion failed", #31).
- No game code rebuild: updating is quick.
- Also has everything in v1.3.13 below.

## v1.3.13 (2026-12-01)
- **Voice packs just work:** an installed voice pack is now used automatically - no file editing. The Switch version
  only switches voices through a hidden setting its menus never show, so the game kept using English (US) voices.
  New: PC Settings > Audio > "Voice language" (Auto = your voice pack's language if one is installed, else English
  (US); or pick a language). It shows which voice packs are installed and applies the next time the game starts. (#35)
- No game code rebuild: updating is quick.
- Also has everything in v1.3.12 below.

## v1.3.12 (2026-12-01)
- **The game code builds much faster:** about 9 minutes instead of 52 for a first start on a test laptop (i7-14650HX),
  less on a fast desktop. A few giant game functions took up to 45 minutes each to compile; the code generator now
  writes them in a shape the compiler handles quickly (same behaviour in the game), and reads more of the game's
  jump tables directly. Updates only recompile the parts of the game code they change.
- Keyboard: in the inventory's hero tab and follower tab, the stick keys now step through the equipment wheel slot by
  slot: Right = next slot clockwise, Left = counterclockwise, Up / Down = the slot across; holding a key keeps
  stepping. Item lists, other menus and controllers work as before. PC Settings > Controls > "Keyboard steps through
  equipment wheel" turns it off. (#31)
- **After updating, the first start builds the game code again, once** (now about 9 minutes on a laptop).
- Also has everything in v1.3.11 below.

## v1.3.11 (2026-12-01)
- Game code build: a safety net in the code generator made some big game functions very slow to compile (one alone
  took about 45 minutes on a test laptop). It now stays only where it's really needed, and the game code is split
  so that later updates only recompile the parts a new version really changes. This first rebuild still takes
  about as long as before; the next updates should be much quicker.
- Mods: **Free Kanai's Cube** now also covers gems: a recipe that needs 3 gems (Augment Ancient Item) works with fewer,
  and the gems you have aren't used up. (#31)
- **After updating, the first start builds the game code again, once.**
- Also has everything in v1.3.10 below.

## v1.3.10 (2026-11-30)
- Controller: L1 / R1 no longer switch to the wrong layout when a window opens. If a shoulder button was still held
  as a vendor, the inventory or another window opened (for example right after a Teleport on R1), the next stick
  movement turned it into "next tab", so the tab moved right by itself and the shoulders seemed swapped. Each
  shoulder button now keeps the layout it was pressed in until you let go of it. (#33)
- No game code rebuild this time: the update starts right away.
- Also has everything in v1.3.9 below.

## v1.3.9 (2026-11-30)
- Mods: **Free Kanai's Cube** now also works when you have none of the materials. Before, it only kept them from being
  taken, so with too few of them the cube still said "Missing core ingredients". Item ingredients (the legendary to
  reforge, the items for the portal recipes) are still needed and work as before. (#31)
- **After updating, the first start builds the game code again, once.**
- Also has everything in v1.3.8 below.

## v1.3.8 (2026-11-30)
- Fixed: the game could stop with "Out of Memory" ("Unable to allocate ... bytes") when entering a rift, taking a
  bounty or loading a new area, after a while of play. Memory itself wasn't short: the game places each piece of game
  data it loads in its own spot of a fixed address range, and that range (4 GB on PC so far) got so cut up that
  there was no gap left for the next big piece. The range is now 8 GB. (#28, #29, #30)
- Fixed: "Guaranteed Legendaries" made every drop in the game legendary. Monster, chest and cache drops are normal again;
  the cheat is meant for Kadala's gambles only (Kanai's Cube recipes always make a legendary anyway). (#31)
- Fixed: "Legendary Drops": Always Ancient now still lets Primals drop at the game's own chance, only real legendaries
  get the Ancient / Primal rank (not gems, materials or low-level items), and No Primal also covers the season's first
  greater rift 70 primal. (#31)
- Fixed: buffs without artwork (most of the offline event buffs from the Mods tab) no longer fill the buff bar with
  empty green boxes; the buffs still work and the real buffs and procs show again. (#31)
- Mods: new cheats **Items Don't Wear Out** and **Altars Need No Ingredients** (Season 28's Altar of Rites). (#22)
- **After updating, the first start builds the game code again, once.**

## v1.3.7 (2026-11-28)
- Mods: new cheat **No amiibo Cooldown**: the amiibo Portal works again at once instead of once a day. (#22)
- If the game stops with "Out of Memory", the log now also says which of the game's memory pools ran out and how full
  it was, to find the cause of a rare crash after long sessions. (#28)
- Also has everything in v1.3.6 below. Coming from v1.3.3 or older, the first start builds the game code again, once.

## v1.3.6 (2026-11-28)
- The **amiibo Portal** works now, without a real amiibo: using it reads a virtual amiibo you pick in
  PC Settings > Mods > **amiibo Portal**. **Loot Goblin** (the default) opens the golden portal to The Vault; **Other
  amiibo** summons a Champion pack (outside town). Once a day each, as on the Switch. Before, the portal waited for an
  amiibo that could never be scanned. (#22)
- Also has everything in v1.3.5 below. Coming from v1.3.3 or older, the first start builds the game code again, once.

## v1.3.5 (2026-11-28)
- Fixed: the main menu froze for about 1.5 seconds each time Challenge Rifts was picked on the game mode page, and
  holding down seemed to skip Challenge Rifts. The game itself kept running: the screen waited for a hero that only
  comes after a loading screen. The screen now waits only after real loading screens. (#22)
- Mods: **Materials Multiplier**: crafting materials and Death's Breath you get (picked up, salvaged, from caches),
  x2 up to x10,000. (#26)
- Fixed: Experience Multiplier, Gold Multiplier and Bigger Stash were not saved, so a choice made in the Mods tab was
  lost when the settings were saved again (they only apply after a restart). They are saved now.
- Also has everything in v1.3.4 below. Coming from v1.3.3 or older, the first start builds the game code again, once.

## v1.3.4 (2026-11-28)
- Fixed: the game could close by itself, with no error, right after one of its scripts hit an error (seen at the end
  of the Jar of Souls event in the Cemetery of the Forsaken, Act 1). The game catches those script errors and goes on,
  as on the Switch, but the step back into the game after the catch was broken on Windows. Any event or quest whose
  script hit an error could end the same way. (#25)
- **After updating, the first start builds the game code again, once.**
- Also has everything in v1.3.3 and v1.3.2 below.

## v1.3.3 (2026-11-28)
- Fixed: switching to Challenge Rifts on the main menu could freeze the game for a moment and drop the frame rate for
  about a second on some graphics cards (seen on a GTX 1060 at 4K). The game no longer rebuilds its screen images when
  the driver only hints that they could be better at the same size. The log now says why whenever it does. (#22)
- Keyboard: with the smooth stick, pressing up and then right quickly (or any big change of direction) no longer moves
  one more step the old way in menus. The new direction now counts at once. (#22)
- Also has everything in v1.3.2 below. Coming from v1.3.1 or older, the first start builds the game code again, once.

## v1.3.2 (2026-11-28)
- Controller: a skill on R1 / RB (such as Strafe) no longer jumps to L2 / LT for a moment in a fight. Holding A on
  something you can act on turned the shoulders over to the menus' layout until A was let go. (#23)
- Fixed: with the keyboard, walking could turn very slowly and late in fights (for example Zoltun Kulle's Soulstone
  Chamber): attacking made the game look like a menu was open, and the stick keys turned at menu speed. Controller
  buttons that moved around mid-fight (#23) had the same cause. (#24)
- Mods: **Bigger Stash**: the stash grows to 20 to 400 slots more than the 20 a new account starts with, without
  buying it. It never shrinks, so the space stays on your account. (#22)
- Mods: **Experience Multiplier** and **Gold Multiplier**: x2 up to x10,000 (gold you pick up; not what vendors pay).
  (#22)
- Mods: **Unlimited Challenge Rift Rewards**: every Challenge Rift you beat in time earns its reward cache, not only
  the first one each week (needs Challenge Rift Offline). (#22)
- Mods: **Keep Heroes Across Seasons**: seasonal heroes of an earlier season play on as seasonal heroes of the season
  you pick, with the seasonal stash, instead of being offered Rebirth. (#22)
- Keyboard: the stick keys now turn smoothly between directions, like yuzu's "Emulate analog with keyboard input"
  (in play too). In the Inventory and Skills menus they turn slower: hold S, add A or D, and let go of both keys when
  the slot you want is lit. PC Settings > Controls > Smooth keyboard stick turns it off. (#20)
- **After updating, the first start builds the game code again, once.**

## v1.3.1 (2026-11-28)
- Faster on older CPUs: the game's 3D models now stay on the graphics card between frames instead of being copied
  there again for every draw. Busy places such as towns with many characters used to slow down on 4-core CPUs even
  with the GPU half idle; in New Tristram the renderer now spends about 40% less CPU time, and its vertex work is
  about 10 times smaller. Thanks to the player who profiled it and found the cause.
- Also has everything in v1.3.0 below: keyboard key-cap button icons, and the smooth key stick in menus. (#20)

## v1.3.0 (2026-11-28)
- Keyboard: in the game's menus, hold one direction key and add a second one to turn the stick slowly toward it; let
  go of the second key to stop. Every equipment slot in the Inventory circle (and every skill choice) can now be
  picked from the keyboard. Walking works as before. (#20)
- **Button icons: Keyboard** (PC Settings > Controls): the game shows your keys as key caps instead of controller
  buttons. On Auto it shows the keys while you play with the keyboard and the controller's buttons once you use the
  controller again. (#20)

## v1.2.7 (2026-11-28)
- If the game stops with its own error (such as "Out of Memory"), the log now says the error, where it came from and
  how much memory the game was using, so a report with the log shows what happened.

## v1.2.6 (2026-11-27)
- Challenges are in the pause menu too, so you can check your progress without leaving the game. (#16)
- Mods: new cheat **No Rift Close Timer**: a rift closes as soon as you turn it in at Orek, without the 30-second
  "Nephalem Rift closes in" wait before the obelisk works again. (#15)
- Mods: new cheat **Unlock All Cosmetics**: every wing, pet, pennant and portrait frame is learned when you enter a
  game, and they stay on your account. (#15)
- Cosmetics the Switch version never had a picture for show their category's emblem instead of the pink
  "i need an icon" box, and their description says they are only included in the PC version.
- Settings that only take effect at a start (Mods, the game blur filter): closing the settings menu after changing
  one asks **Restart Now** or **Later**; Restart Now closes the game and starts it again.
- PC Settings > Quit has **Restart Game**: closes the game and starts it again.
- **After updating, the first start builds the game code again, once.**

## v1.2.5 (2026-11-27)
- Mods: All Difficulties now also opens Torment VII-XVI in Game Settings (they stayed "locked until level 70"). (#15)
- Mods: Auto Pickup now picks up gear and gems too, not only gold and materials. (#15)
- Season buffs: the Anniversary buffs show a name under Status Effects instead of "!!Missing!!". (#15)
- **After updating, the first start builds the game code again, once.**

## v1.2.4 (2026-11-26)
- Fixed a crash later in the game when the game's scripts hit an error (seen in Act 5). The v1.2.1 fix kept a spot for
  every place the scripts were called from and ran out of spots after a few minutes of play.

## v1.2.3 (2026-11-26)
- Text is readable again at Internal resolution 720p (letters were missing pixels and looked broken).

## v1.2.2 (2026-11-26)
- Fixed rare black rectangles in some areas (seen in the desert and swamp maps). The v1.2.0 dye fix read two other
  colour tables of the game wrong; all three are read right now.

## v1.2.1 (2026-11-25)
- Fixed a crash when the game's scripts hit an error (seen at the start of Act 4).

## v1.2.0 (2026-11-25)
- Starts on more graphics drivers: it no longer asks for Vulkan features the driver doesn't have (Proton on ARM /
  Adreno failed at launch). (#10)
- A crash no longer says "your game files are incomplete" (that check counted another game's files).

## v1.1.0 (2026-11-24, release v2026.11.24)
- **Mods** in PC Settings > Mods: offline seasons 14-40 with the Season Journey and seasonal heroes, season buffs and
  events, every cheat from d3hack moved to this game version (god mode, no cooldowns, instant crafting, movement and
  attack speed, always ancient / primal, auto pickup and more) and Challenge Rift offline. All off by default. Thanks
  to d3hack and Diablo III Mobile (credits in the README). (#4)
- **Open source under the GPL version 2** (it was "view only" before).
- **Voice packs:** your own voice pack NSPs in the `data` folder are unpacked once and the game can use that language.
- **Fixes:**
  - Nintendo button prompts now show the white A / B icons. (#6)
  - Controller layout set to Xbox now shows Xbox prompts with any controller.
  - The name keyboard can type Cyrillic, Greek and accented letters. (#5)
  - The Challenges entry (achievements) is back on the More page offline. (#3)
  - RB / LB switch tabs in menus again, at vendors and artisans too. (#2)
  - Dyes show their real colours (they read the wrong colours, with black blocks). (#2)
  - Xbox and other controllers without a touchpad: View opens the game menu (Options, Change Difficulty); PC
    Settings open with View + Menu together. (#2)
  - Ultrawide (21:9, 32:9) screens: the game stays 16:9 with black bars instead of stretching. (#8)
- **After updating, the first start builds the game code again, once** (a progress window, like the first setup).
  Your saves and settings stay.

## v1.0 (2026-11-18, release v2026.11.18)
- First public release: the game from the title screen on, couch co-op, resolutions up to 8K with FSR 1 and SMAA,
  60 / 120 fps, PlayStation and Xbox button prompts, PC Settings in the game's own style, offline play.

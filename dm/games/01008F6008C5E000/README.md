# Pokémon Violet (`01008F6008C5E000`)

Base game 1.0.0 (v0), SDK 13.3.5, Game Freak's Trinity engine on NVN.
Pokémon Scarlet's twin ([0100A3D008C5C000](../0100A3D008C5C000/README.md)):
the same `sdk` (`3644a676…`) and `subsdk0` (`d0f13015…`, Nintendo's movie
module) builds, byte for byte; only `main` is a build of its own
(`959ed651…`, Scarlet's is `ca44e7dd…`). Everything in Scarlet's note about
the engine, memory, shaders, pipeline preparation and its open items holds
here; this note gives only what differs or was checked again. The profile is
Scarlet's with Violet's title, name, IPA name, build row and shader tables.
Playable on the Mac: language, look and name selection, the academy settings,
the opening, the Paldea flyover, getting up in the bedroom, walking, camera
control, the main menu and autosave, and reloading that save. iPhone testing
is pending; no IPA has been built yet.
<!-- PEANUTS: retain the verified Mac route and record the Android update. -->
Select the tested Mac 1.0.0 route with
`scripts/build_ipa_from_nsp.py <dump folder> --platform mac -p v0`.

<!-- PEANUTS begin -->
## Peanuts Native on Android

- 4.0.0 (`v786432`), main `709bfd66115298640155fcc4979dba15`, SDK 13.3.13,
  add-on `01008F6008C5F001`. The game reported and mounted the add-on on Thor.
- The PC split found the same 35,937 shader keys and 28,299 variation pairs
  as Scarlet 4.0.0. The targeted scan read only `arc/data.trpfs` and matched
  the full tables. The timing plan uses the same period table as Scarlet,
  with every original instruction checked against Violet's executable.
- Violet uses the same allocator reservation and offline BLE behavior as
  Scarlet. [Violet 4.0.0 bring-up report](https://github.com/seedds/nxnative/issues/207)
- On AYN Thor with Turnip v26.2.0-R5, language and character setup led to the
  academy opening. The 23-word timing plan and elapsed-time row both applied.
  During the final 300-frame interval, frames displayed for two refreshes each
  at 59.85 Hz. The player selected Stop before the opening reached free movement.
<!-- PEANUTS end -->

## With the Compass mod

Pokémon Compass v2.1.1.1 (Violet Standalone) is an exl / EmuiineX mod: one
module, `exefs/subsdk9`, 93,829 bytes, build `3933a374b51f6581d50c6fe1ebd88088`,
text `0x1f780`, ro `0x20000`..`0x279f0`, data `0x28000`..`0x2b608`, bss
`0x119f8`. It calls `MapProcessMemory` (0x74) and `UnmapProcessMemory` (0x75),
which `dm/host/hle_svc.c` answers with a real alias: the module's span is moved
into a memfd and mapped a second time at the address the mod chose
([memory](../../../docs/reference/memory.md#svc-mapprocessmemory-shares-and-refuses-a-busy-destination)),
so a write through the alias reaches the game's own pages, which is what its
`~RwPages` / `Hook` path does (`str [x19],#4`, then a compare of the two views,
then an icache flush of the original). Inside the alias the pages that hold the
host's words - this build's `subsdk9.changed.tsv` runs and the key page - get
private copies, so the mod cannot un-rewrite a site the rewriter made - but the
module's own text stays shared, because patching text is what the mod does and
24% of main's text pages carry a changed word (none of the seven hook
windows' pages does, measured
against the pack's table). Its own `subsdk9+0 +0x20000` map
holds all 43 of those runs, so refusing such a map would break a map the mod
makes on purpose. `DM_SVC_MAP_SNAPSHOT=1` selects the
old copy for A/B. Not yet run on a phone: the mod reached its page remap and
stopped there because the refused source was `main`'s hook site computed from
the wrong module, the pack having no `rtld` while the mod's module table is
positional
([memory](../../../docs/reference/memory.md#a-code-mods-module-table-is-positional-so-the-pack-carries-the-games-rtld)).
The profile names `rtld` first now, and a pack built with it plays: see **Runs on this phone**.

### Runs on this phone

Resolved 2026-11-29. The mod's pack has to be built with the profile's row, since the
launcher refuses a pack whose modules do not each carry the rewriter key file
`pack_android.py` writes, and `rtld` must be first of them. A pack built that way
(`scripts/pack_android.py --modules rtld,main,subsdk9,sdk --mod-exefs subsdk9=<mod>/exefs/subsdk9`,
88.7 MiB, four module binaries each with its key file)
plays on an AYN Thor Max on **both** GPU drivers: Turnip (driver ID 18) to frame 2017
and the system Adreno 740 (driver ID 8, Vulkan 1.3.128) to frame 3385, each with all
**10** `MapProcessMemory` alias mappings taken, **0** `CRASH` and **0** `assert` lines
under the save copy at `saves-test/compass-1129-2148` with `DM_KEYS=f1:A~0.1*3000/12`
pressing A through the starter.

The commands for this path, and what a start's log has to show, are in
[TESTING.md](../../../android/TESTING.md#a-code-mod-on-the-phone); the figures above are this game's.

Two things stood between that pack and a frame, both in the launcher rather than the
host. A pack built with the *normal* row SIGILL'd at `main+0x1781000`, the hook window
zeroed from `pc` onward: its `subsdk9` code was in the process but not its `romfs`, so
the mod built its hook from data that was not there
([packing](../../../docs/reference/packing.md#a-pack-built-with-a-code-mod-runs-its-code-without-its-files-android))
- `dm/games/README.md`'s `module` rows now compose the variant's row, and
`ModStore.loadsModule` reads the pairing back off the pack. And `romfs/` follows its
`exefs/`: this mod ships **139 MiB** across **21** roots (`appli`, `arc`, `audio`,
`avalon`, `chara`, `demo`, `effect`, `font`, `landmark`, `MapLayer`, `Model`, `Movie`,
`Object`, `OpenWorldMap`, `PokamonPlusDex`, `PromptWindows`, `sd`, `Text`, `ui`,
`vmi`, `zone`) which the game reads through its own `rom:` mount, so the variant must
be started with the overlay line, and a start that loads its code without it is the bug
above rather than a mode.

Still open on this game: a pack built **entirely by the app** is unproven, because the
Android build carries the pack engine as a fake (`-PnxPackEngine=fake`) and the real one
needs the native stage built on the Mac; and a mod that only patches stock modules still
carries no name for the pack to record.

Confirmed again by hand on 2026-12-01 with the diagnostic env lines removed: the player's own save copy
(`saves-real/01008F6008C5E000`, copied from the release app's save, backed up to `save-backups/real-2026-12-01`)
and Turnip 27.0.0-R2 picked in Game settings boot and play, with no scripted input. Cutscenes run better on Turnip
than under the forced system driver. One run (2026-12-01 20:28) crashed at `main+0x1781000` with the overlay applied
and all ten aliases taken, on the save that had two days of scripted A presses on it; the configuration then booted
clean, the crash was not reproduced, and it is left **unresolved and not pursued** by the user's choice rather than
explained — so the paragraph above attributes that signature to a missing overlay only for runs that truly lack one.

The phone kept one stronger leg of the same build: the 2026-11-30 07:20 run of the pack folder named
`s1-current-profile-20261129223105/pack`, which the launcher does not recognise as a mod's, composed **one**
`DM_ROMFS_OVERLAY` line, took all **10** aliases and reached frame 3493 with no crash on the system driver —
the best device evidence that a code mod's files follow its code. Its log, the 2026-11-29 23:11/23:12 pair and
both 2026-12-01 runs all report `DM_BUILD_COMMIT=cb30de45`: that APK was built with the pack's-modules rule in
its tree before the rule was committed, so those runs cover it, and the branch's commits after it are
documentation and tooling only.

## What it needs

The same keys as Scarlet's profile, for the same reasons
([Scarlet, Memory](../0100A3D008C5C000/README.md#memory)): the alias region
for the host's StandardAllocator cap, `mem_map_limit` (now every game's default) for the startup
probe of all allocatable memory, `depth_mode zero` for the game's
near = 0 depth mode, and `pad_layout full`. The 62 MB node-area cut and the
alignment of large regions come with the `sdk` build (`dm/tools/sdk_patches.py`
and the SDK-wide rule). No host code is keyed to either game's `main`.

No `patches.py`.

## Files and shaders

- The base NSP extracts cleanly: 24 RomFS files, 6,369.2 MB, with the same
  layout as Scarlet's (`arc/data.trpfs` is the `romfs_marker`). The supplied
  DLC is a licence-only NSP, as for Scarlet.
- Shaders: 30,142 (14,999 vertex, 15,057 pixel, 86 compute; 40 in `main`),
  the same as Scarlet's. The split's tables (`shader_map.tsv`,
  `shader_facts.tsv`, `shader_pairs.tsv`, `pso_pairs.tsv`) have the same data
  rows as Scarlet's, byte for byte; only the map's header note differs. The
  prewarm list is Scarlet's (it names shaders by content key).
- Chain `b3ca4b7c621f`: all 30,142 translate and compile for the Mac, with no
  undecoded bindings. Each shader's cache key covers the profile, so Violet's
  build translates every shader again; with `DMSH_PREFILL` naming Scarlet's
  Mac library root, 19,949 Metal libraries were filled from Scarlet's build.
  The offline pipeline prebuild built 24,481 bases from 24,487 pairs
  (6 left to the draws, 0 failed) in 28 minutes.

## Performance

- On the Mac, with the build's pipeline archive: 30 fps as on the Switch
  (frame time p50 33.33 ms, p95 under 34 ms) through character selection, the
  opening and the bedroom; resident memory up to 4.7 GB, GPU allocations about
  1.6 GB. The only red line is the conservative-raster dilation diagnostic,
  as on Scarlet.
- **Open, not reproduced:** one frame of the first gameplay run took 42.5 s
  (frame 12,047, 454 s in), with 71 ms of submit and present and 11 ms of GPU
  time in it: the process waited rather than worked. It followed a covered
  window and a drawable resize to 2560x1440 in the same run, and overlapped
  another session's game host. Three later reload runs (frames 1,500 to 8,700)
  show nothing like it: worst frame 271 ms, worst p95 34.6 ms.

## Mac routes

- The work folder's `run/boot.sh <name> [seconds] [VAR=value ...]` runs the
  build headless with its own host copy (`build/vihost`), the build's pipeline
  archive (`DM_PSO_ARCHIVE`, the `_build/run/pso_archive` the NSP script
  prebuilt; without it a run from another folder prebuilds 24,487 pairs again
  before the first frame) and `DM_PRESENT_LINK=0`. Without the latter, a
  window covered mid-run presents about once a second and the game ran at
  about 12 fps.
- A fresh save reaches the bedroom with Scarlet's route: `DM_KBD=Taylor` and
  `DM_KEYS="f300:A,f600:LUp+LLeft~0.3,f660:A,f1000:A,f1300:A*90/90,f10300:LDown~2"`.
  It picks a different look than on Scarlet. The flyover plays around present
  frame 6,000, the get-up prompt around 9,900, and the player stands in the
  bedroom from about 10,600.
- `run/save_ref` is the autosave from that route; it loads at the desk. Then
  `DM_KEYS="f300:A*5/150"` gets up; the left stick walks, the right stick
  turns the camera, X opens the main menu.
- **Observed, not a fault:** holding the right stick toward the wall by the
  bed turns the camera into the wall: about 90 frames (3 s) are black (the void
  behind the room set) with the wall's lit edge at the right, while the
  "Now saving" overlay keeps drawing, and the camera comes back when the
  player moves. This looks like the game's own camera collision; it has not
  been compared with a Switch.

## Open

- iPhone gameplay, device memory and touch controls are untested; no IPA has
  been built. Build its iOS shaders with Scarlet's iOS libraries as prefill
  (`DMSH_PREFILL=<Scarlet Mac root>=<Scarlet iOS root>`) when they are on
  disk.
- <!-- PEANUTS --> On-device timing, cold shader preparation and gameplay on 4.0.0 still need verification.
- Outdoor exploration and battles have not been validated, as on Scarlet.
- <!-- PEANUTS --> [The freeze in Trinity's rendezvous](../../../docs/reference/threads.md#trinitys-rendezvous-loses-its-release-on-apple-cores)
  was reported here too, based on return addresses. The match between Violet's
  completer and the rewriter's barrier rule remains unchecked on affected builds.
- [Conservative rasterization](../../../docs/reference/rendering.md#conservative-rasterization-remains-unimplemented)
  is unimplemented, as on Scarlet.

## Found on this game

Nothing new: the findings are Scarlet's ([Found on this game](../0100A3D008C5C000/README.md#found-on-this-game)), except:

- A code mod's pack can run its code without its files: `SIGILL` at `main+0x1781000`
  with the page zeroed from `pc` onward, and no `DM_ROMFS_OVERLAY` line in the log
  ([packing](../../../docs/reference/packing.md#a-pack-built-with-a-code-mod-runs-its-code-without-its-files-android))
  — found and fixed on this game, measured in **Runs on this phone**.
- A code mod's module table is positional, so the pack carries the game's
  `rtld` ([memory](../../../docs/reference/memory.md#a-code-mods-module-table-is-positional-so-the-pack-carries-the-games-rtld)).

### Why the alias had to share text (moved out of the general reference 2026-11-27)

- `main`'s rewriter density: **3,190 of its 13,375 text pages** carry at least one of its 104,184 changed words (23.9%). Sealing text pages that hold a host word would put roughly every fourth patch into a private copy and bring back the `~RwPages` identity break at `subsdk9+0x16110` — which is why the rule is "text stays shared, host-owned non-text pages get copies".
- The seven Compass hook windows are clean at **page** granularity, not only word granularity: none of `main+0x3b000, 0x4c000, 0x1083000, 0x1141000, 0x114e000, 0x1781000, 0x183b000` carries a changed word. That is what makes the shared-text rule safe on this title; it is not a general proof.
- `subsdk9+0 +0x20000` (its first map) contains **all 43** of `subsdk9`'s changed words, in 7 text pages — the first map a mod makes is deliberately over its own patched code, so a host that refuses such a map rather than aliasing it privately is wrong by construction.
- The destination the copy path collided with was `0x47355e0000`, inside `mem_stack`, with the heap starting at `0x4738000000`.
- The refused claim in the run before the seal fix: source `0x7650369000` = `subsdk9 base + 0x1781ce8` page-aligned, which is the mod's hook constant applied to the wrong table entry — entry 1 was `subsdk9` because `rtld` was missing from the loaded row.

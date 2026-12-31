# WorldWhisper

A diary your Minecraft world writes for you. Native mod for Minecraft Bedrock on Android, loaded by LeviLauncher.

## Features
- **Biome diary:** records the first time you reach each biome, with position and dimension.
- **Memories:** save the spot you are standing on; delete it by number.
- **Milestones:** first Nether visit, first End visit, first memory.
- **Living Atlas:** a draggable diary with Overview, Biomes, Memories, Timeline and Milestones.
- **One button:** a book icon opens or closes the diary. Bookmarks change section and arrows turn pages. Drag the icon, or drag the diary by its top edge.
- Separate data for each local world. Nothing is uploaded.

## Requirements
- Android, arm64-v8a
- LeviLauncher
- Minecraft Bedrock 1.26.71 (tested on 1.26.71.1)

## Install
1. Download `WorldWhisper.mcmod` from the Actions artifacts.
2. Import it in LeviLauncher and enable it.

## Use
Open Mod Menu > WorldWhisper.

| Setting | What it does |
| --- | --- |
| Save Memory Button | Saves your current position |
| Atlas Visible | Shows or hides the atlas |
| Delete Memory Number | The N in "Memory N" |
| Delete Memory Button | Deletes that memory. There is no undo |

## Data and log
- One JSON file per world, in `Android/media/org.levimc.launcher/WorldWhisper/worlds`.
- Android normally deletes this folder when the launcher is uninstalled. Copy it elsewhere first, or keep app data if the uninstall dialog offers it.
- Saves from 1.0.0 are copied over when you open the world; the originals stay. `.prev` holds the previous save and is used if the main file is damaged.
- `worldwhisper.log` is in the mod's config folder.

## Build
Push to GitHub and run the **Build** workflow. It uses xmake and NDK r28c and uploads `WorldWhisper.mcmod`.

## Test status
Tested on a device up to 0.2.0: biome recording, memories, restart persistence, Nether, End, milestones and the atlas pages.
The 1.1.0 diary, its touch controls and dragging have not been tested on a device yet.

## Known limits
- Local worlds only; servers and Realms are not recorded.
- No field notes, search, renaming or structure milestones yet.
- Game updates can break the hooks and signatures.

## Credits and license
GPL-3.0-or-later. See `NOTICE.md` for credits to BedrockTools, GenderMod and Flashback.

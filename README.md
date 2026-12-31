# WorldWhisper

A diary your Minecraft world writes for you. Native mod for Minecraft Bedrock on Android, loaded by LeviLauncher.

## Features
- **Biome diary:** records the first time you reach each biome, with position and dimension.
- **Memories:** save the spot you are standing on; delete it by number.
- **Milestones:** first Nether visit, first End visit, first memory.
- **Living Atlas:** an on-screen journal with Overview, Biomes, Memories, Timeline and Milestones.
- **On-screen buttons:** ATL opens or closes the atlas, TAB changes section, PG turns the page.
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
| Atlas Next Section Button | Changes the atlas section |
| Delete Memory Number | The N in "Memory N" |
| Delete Memory Button | Deletes that memory. There is no undo |

## Data and log
- One JSON file per world, in the `worlds` folder of the mod's data directory. When a 0.1.0 save is upgraded, a `.bak` copy is kept.
- `worldwhisper.log` is in the mod's config folder.

## Build
Push to GitHub and run the **Build** workflow. It uses xmake and NDK r28c and uploads `WorldWhisper.mcmod`.

## Test status
Tested on a device up to 0.2.0: biome recording, memories, restart persistence, Nether, End, milestones and the atlas pages.
The 1.0.0 Living Atlas, its buttons and the loading delay have not been tested yet.

## Known limits
- Local worlds only; servers and Realms are not recorded.
- No field notes, search, renaming or structure milestones yet.
- Game updates can break the hooks and signatures.

## Credits and license
GPL-3.0-or-later. See `NOTICE.md` for credits to BedrockTools, GenderMod and Flashback.

# DBDAssetRegistry

## Purpose

DBDAssetRegistry is an ASI plugin for the game process. It adds extra assets and maps to the runtime asset registry. It also repairs two runtime caches that ignore assets scanned after startup:

- the map selection cache in `UContentScheduleManager`
- the tile Blueprint cache in `UObjectLibrary`

The plugin is useful for map mods. A map mod adds a map template, tiles, props, DataTables, an icon and audio files to a pak. The cooked asset registry is static. The game does not see the new packages at startup. The plugin scans the new files. It then refreshes the map list cache and injects the new tile Blueprint records into the tile library.

## Files

- `DBDAssetRegistry/AssetRegistryAddons.cpp` - config parser, asset scans, map cache refresh and tile cache hook.
- `DBDAssetRegistry/AssetRegistryAddons.h` - class state and cached tile data.
- `DBDAssetRegistry/GameThread.cpp` - `ProcessEvent` hook and game-thread callback.
- `DBDAssetRegistry/main.cpp` - ASI entry point.
- `DeadByDaylight/Content/AssetRegistryAddons.txt` - config file. The plugin creates it on first start.

## Configuration

The plugin finds the game root from the ASI module path or the executable path. It looks for the `DeadByDaylight\Content` folder. The config file is `DeadByDaylight\Content\AssetRegistryAddons.txt`.

Each non-empty line is one entry. Lines that start with `#`, `;` or `//` are comments.

```text
# One file
/Game/ProceduralLevelGeneration/TiledMaps/Completed/01-Industrial/Ind_Custom.uasset

# One folder (recursive)
/Game/ProceduralLevelGeneration/TiledMaps/Completed/
/Game/Blueprints/Tiles/<Theme>/
/Game/Blueprints/Props/<Theme>/
/Game/Data/Dlc/<Dlc>/LevelGen_ThemePropertiesDB.uasset
/Game/Data/Dlc/<Dlc>/ProceduralMaps.uasset
```

The plugin accepts two path formats:

- `/Game/...` - a virtual package path.
- `DeadByDaylight/Content/...` - an FModel-style path. The plugin converts it to `/Game/...`.

Use file entries when possible. A folder scan is more expensive than a file scan. Folder entries under `/Game/Blueprints/Tiles/` are also used for tile cache injection. An entry that contains the `TiledMaps/Completed` path segments triggers the map cache refresh.

## How it works

1. The ASI loader loads the plugin in a worker thread.
2. The plugin resolves the game content path and reads the config file.
3. It waits until the game world and game instance exist.
4. `GameThread.cpp` hooks `ProcessEvent` with MinHook. The hook calls the original function first. It then runs the plugin callback on the game thread every 100 ms. A named mutex serializes hook installation with other mods that hook `ProcessEvent`.
5. When the runtime asset registry is available, the plugin scans each entry:
   - File entry: `AssetRegistry.ScanFilesSynchronous` with `bForceRescan = true`.
   - Folder entry: `AssetRegistry.ScanPathsSynchronous` with `bForceRescan = true`.
6. The plugin counts the assets with `GetAssetsByPackageName` or `GetAssetsByPath` and writes the result to the log.
7. The plugin collects scanned tile `FAssetData` records and installs the `UObjectLibrary::GetAssetDataList` hook.
8. If the config contains a `TiledMaps/Completed` entry, the plugin calls the `UContentScheduleManager` refresh routine after the scan.

## Map cache interception

The game keeps a theme-to-maps cache in `UContentScheduleManager`. The manager is a field of `UDBDGameInstance` (`ContentScheduleManager`). At startup, the manager builds the cache from the assets under `/Game/ProceduralLevelGeneration/TiledMaps/Completed`. It matches each `LevelGen_ThemePropertiesDB` row `MapPath` value against the asset paths.

`GetAvailableMaps` copies this cache and sends the rows to `UMatchManagementScreen::SetMapsData`. It calls the refresh routine only when the cache is empty. After startup, the cache is not empty. A map scanned later stays out of the map selection list.

The plugin detects a config entry with the `TiledMaps/Completed` segments. It sets `requiresMapLibraryRefresh`. After the asset scan, `ResetMapLibraryCache` gets the manager from `UWorld -> OwningGameInstance -> ContentScheduleManager` and calls the game's own refresh routine. The routine clears and reloads `_availableMapLibrary` from the updated asset registry. It also rebuilds the theme-to-maps cache.

Do not clear `_availableMapLibrary` only. That does not rebuild the theme-to-maps cache. The map list still stays stale. Use the game's refresh routine.

## Tile cache interception

When a map loads, the game creates a tile library (`UObjectLibrary`). A tile library has `bHasBlueprintClasses = true` and an `ObjectBaseClass` that is `ATile` or a subclass of `ATile`. The game calls `UObjectLibrary::GetAssetDataList` to get the tile records.

A cooked runtime scan creates Blueprint `FAssetData` records without the `ParentClass` tag. `UObjectLibrary` filters Blueprint records by this tag. It drops the new tile Blueprints. Only tiles that are already in the prebuilt asset registry load.

The plugin fixes this in three steps:

1. `BuildTileAssetCache` calls `AssetRegistry.GetAssetsByPath` for each config folder under `/Game/Blueprints/Tiles/`. It resolves each candidate with `UAssetRegistryHelpers::GetClass` and keeps only classes derived from `ATile`. Non-tile Blueprints in those folders (for example props under `Tiles/<Theme>/Props`) are skipped and logged. It stores pointers to the accepted `FAssetData` records. The raw result arrays stay alive for the process lifetime.
2. `InstallTileLibraryHook` finds `UObjectLibrary::GetAssetDataList` in the `ObjectLibrary` default object vtable and hooks it with MinHook. The virtual function slot is at vtable byte offset `+0x298`.
3. `HookGetAssetDataList` calls the original function first. It then checks the library:
   - `bHasBlueprintClasses` must be true.
   - `ObjectBaseClass` must be non-null.
   - `ObjectBaseClass` must be `ATile` or a subclass of `ATile`.

   The hook appends each cached tile record that is not already in the output array. It grows the output array with the game's `FMemory::Realloc` and copies records with the game's `FAssetData` copy constructor. This keeps the runtime allocator and reference counting correct. Duplicate records are skipped.

## How to find the caches and offsets

The two projects share the same source. Only three executable RVAs change. They are at the top of `AssetRegistryAddons.cpp`:

- `FMemoryReallocRva`
- `FAssetDataCopyCtorRva`
- `ContentScheduleManagerRefreshThemeRecordRva`

Use these steps for a new executable:

1. Generate an SDK dump for the executable.
2. Find the `UDBDGameInstance::ContentScheduleManager` property offset. Use it to read the manager pointer from the game instance.
3. Find the `UContentScheduleManager` fields in the SDK:
   - `_availableMapLibrary` is a pointer to `UObjectLibrary`.
   - The theme-to-maps cache is a `TMap`. In the reference layout, it is near the start of the object (example offset `+0x48`). Check the real offset in the SDK and in a debugger.
4. Find `UObjectLibrary::GetAssetDataList`. Use the virtual function order in the SDK, or read the `ObjectLibrary` default object vtable. The byte offset is the slot index multiplied by 8. The reference layout uses `+0x298`.
5. Find the map cache refresh function:
   - Search the executable for strings with `TiledMaps/Completed`.
   - Find the functions that reference these strings.
   - The refresh routine calls `UObjectLibrary` methods to clear and load assets, then rebuilds the theme map.
   - Use `GetAvailableMaps` as a second anchor. Trace it from the manager field to the `TMap` copy and the call to `UMatchManagementScreen::SetMapsData`. The refresh routine fills the same `TMap` from the asset registry.
   - In the reference layout, the refresh routine calls `UObjectLibrary` vtable slots `+0x2A0` (clear), `+0x2D0` (load assets from path) and `+0x298` (`GetAssetDataList`). Check these calls in the disassembler.
6. Find the tile hook target:
   - Break on `UObjectLibrary::GetAssetDataList` while a map loads.
   - Inspect `bHasBlueprintClasses` and `ObjectBaseClass`. Tile libraries use an `ATile`-derived base class.
   - Compare a tile record from the prebuilt asset registry with a record from `ScanPathsSynchronous`. The scanned record has no `ParentClass` tag. This confirms the filter problem.
7. Find `FMemory::Realloc` and the `FAssetData` copy constructor:
   - Use the SDK and disassembler to find the array growth and copy code.
   - Check `sizeof(FAssetData)` in the SDK. Keep the static assertion in the source.
   - Test the hook with a small tile folder. Check the injection log line.

Test each offset in a debugger before you build the plugin. RVAs change when the executable changes.

## Logs

The plugin writes messages with the `[DBDAssetRegistry]` prefix. Check these lines:

- `Parsed N entry/entries`
- `Scanning folder "..."` or `Scanning file "..."`
- `Folder "..." scanned in N ms, N asset(s) found in AssetRegistry`
- `Cached N tile asset(s) from "..." for UObjectLibrary injection (... non-tile entry/entries skipped)`
- `Skipping non-tile asset "..." (class "...")`
- `Hooked UObjectLibrary::GetAssetDataList at 0x...`
- `Injected N scanned tile asset(s) into UObjectLibrary::GetAssetDataList`
- `Refreshed ContentScheduleManager theme record map from AssetRegistry (..., result true)`

## Build and deploy

1. Open `DBDAssetRegistry.sln`.
2. Select `Release` and `x64`.
3. Build the `DBDAssetRegistry` project.
4. Copy `x64\Release\DBDAssetRegistry.dll` to `DeadByDaylight\Binaries\ASI Mods\DBDAssetRegistry.asi`.
5. Start the game. The plugin creates the default config file if it does not exist.
6. Add the map files and folders to `DeadByDaylight\Content\AssetRegistryAddons.txt`.

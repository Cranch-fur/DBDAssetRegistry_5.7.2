#pragma once
#include "Utilities.h"
#include "GameThread.h"

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>





class AssetRegistryAddons
{
private:
	static inline const ULONGLONG updateIntervalMs = 100;

	struct Entry
	{
		bool isFolder = false;
		bool convertedFromFModel = false;
		int lineNumber = 0;
		std::wstring originalPath;
		std::wstring virtualPath;
		std::wstring packagePath;
		std::wstring physicalPath;
	};

	/*
		AssetRegistry's cooked-package scan creates Blueprint entries without tags. UObjectLibrary's
		blueprint lookup filters on the ParentClass tag, so scanned tile blueprints are dropped and only
		tiles already present in AssetRegistry.bin are loaded. Cache the scanned tile FAssetData entries and
		append them to UObjectLibrary::GetAssetDataList for tile libraries.

		Tile folders can also contain non-tile Blueprints (for example props under Tiles/<Theme>/Props).
		The game assumes every injected entry is an ATile subclass, so each candidate is resolved and only
		classes derived from ATile are cached.
	*/
	struct TileAssetCache
	{
		std::vector<const SDK::FAssetData*> entries;
	};

	static inline std::filesystem::path configFilePath;
	static inline std::filesystem::path gameContentPath;
	static inline std::vector<Entry> entries;
	static inline std::vector<TileAssetCache> tileAssetCaches;
	static inline SDK::UClass* tileBaseClass = nullptr;
	static inline void* getAssetDataListTarget = nullptr;
	static inline void* originalGetAssetDataList = nullptr;
	static inline bool isTileLibraryHookInstalled = false;
	static inline bool hasLoggedTileInjection = false;
	static inline bool isApplied = false;
	static inline bool hasLoggedWaitingForRegistry = false;
	static inline bool requiresMapLibraryRefresh = false;
	static inline bool isMapLibraryCacheReset = false;

	static bool ResolvePaths(HMODULE module, std::filesystem::path& outContentPath, std::filesystem::path& outConfigPath);
	static bool EnsureConfigFileExists(const std::filesystem::path& configPath, bool& outCreated);
	static bool ReadConfigFile(const std::filesystem::path& configPath, std::string& outContent);
	static void ParseConfigFile(const std::string& content, const std::filesystem::path& contentPath);

	static bool ApplyEntries(SDK::UObject* registryObject);
	static void BuildTileAssetCache(SDK::UObject* registryObject);
	static bool InstallTileLibraryHook();
	static void __fastcall HookGetAssetDataList(SDK::UObjectLibrary* library, SDK::TArray<SDK::FAssetData>* outAssetData);
	static void ResetMapLibraryCache();
	static bool ScanFile(SDK::UObject* registryObject, const std::wstring& physicalPath);
	static bool ScanFolder(SDK::UObject* registryObject, const std::wstring& folderPath);
	static int CountAssets(SDK::UObject* registryObject, const std::wstring& packagePath, bool isFolder);
	static void Update();


public:
	static void Init(HMODULE module);
};

#include "AssetRegistryAddons.h"
#include "SDK/AssetRegistry_parameters.hpp"
#include "MinHook.h"


namespace
{
	/*
		5.7.2 executable offsets (verified against E:\DBD 5.7.2\DeadByDaylight\Binaries\Win64\DeadByDaylight-Win64-Shipping.exe).
		UObjectLibrary::GetAssetDataList is virtual at vtable + 0x298 (same UE 4.27 layout as 6.7.2).
		FMemory::Realloc and FAssetData's copy constructor are used to append FAssetData entries with the
		engine's own allocator/reference counting.
	*/
	constexpr uintptr_t FMemoryReallocRva = 0x4CCDF50;
	constexpr uintptr_t FAssetDataCopyCtorRva = 0x46302E0;
	constexpr uintptr_t ContentScheduleManagerRefreshThemeRecordRva = 0x4230510;
	constexpr size_t UObjectLibraryGetAssetDataListVtableOffset = 0x298;

	struct RawFAssetDataArray
	{
		SDK::FAssetData* data;
		int count;
		int capacity;
	};
	static_assert(sizeof(SDK::FAssetData) == 0x78, "Unexpected FAssetData size for this SDK");

	const char* configTemplate =
		"# AssetRegistryAddons.txt\r\n"
		"# This file adds extra asset files and folders to the game's runtime AssetRegistry.\r\n"
		"# Each non-empty line is one entry. Lines starting with #, ; or // are comments.\r\n"
		"#\r\n"
		"# File entry example (scans one specific asset or map file):\r\n"
		"# /Game/ProceduralLevelGeneration/TiledMaps/Completed/01-Industrial/Ind_Custom.uasset\r\n"
		"#\r\n"
		"# Folder entry example (recursively scans every asset and map in the folder):\r\n"
		"# /Game/ProceduralLevelGeneration/TiledMaps/Completed/\r\n"
		"#\r\n"
		"# Scanning a whole folder is more expensive than scanning a specific file,\r\n"
		"# so prefer file entries when possible.\r\n";


	std::wstring ToLower(std::wstring value)
	{
		for (wchar_t& character : value)
			character = static_cast<wchar_t>(std::towlower(character));

		return value;
	}

	bool EndsWithIgnoreCase(const std::wstring& value, const std::wstring& suffix)
	{
		if (value.size() < suffix.size())
			return false;

		return ToLower(value.substr(value.size() - suffix.size())) == ToLower(suffix);
	}

	bool ContainsTiledMapsCompletedFolder(const std::wstring& virtualPath)
	{
		const std::wstring firstFolder = ToLower(L"TiledMaps");
		const std::wstring secondFolder = ToLower(L"Completed");

		bool previousWasFirst = false;
		size_t start = 0;
		while (start <= virtualPath.size())
		{
			size_t end = virtualPath.find(L'/', start);
			if (end == std::wstring::npos)
				end = virtualPath.size();

			const std::wstring segment = ToLower(virtualPath.substr(start, end - start));
			if (previousWasFirst && segment == secondFolder)
				return true;

			previousWasFirst = (segment == firstFolder);

			if (end == virtualPath.size())
				break;

			start = end + 1;
		}

		return false;
	}

	std::string WideToUtf8(const std::wstring& value)
	{
		if (value.empty())
			return std::string();

		const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
		if (size <= 0)
			return std::string();

		std::string result(static_cast<size_t>(size), '\0');
		WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
		return result;
	}

	bool Utf8ToWide(const std::string& value, std::wstring& outValue)
	{
		if (value.empty())
		{
			outValue.clear();
			return true;
		}

		const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
		if (size <= 0)
			return false;

		outValue.assign(static_cast<size_t>(size), L'\0');
		MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), outValue.data(), size);
		return true;
	}

	std::string TrimAscii(const std::string& value)
	{
		size_t first = 0;
		while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first])))
			first++;

		size_t last = value.size();
		while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1])))
			last--;

		return value.substr(first, last - first);
	}

	std::wstring NormalizeVirtualPath(const std::wstring& value)
	{
		std::wstring result;
		result.reserve(value.size());

		for (wchar_t character : value)
		{
			if (character == L'\\')
				character = L'/';

			if (character == L'/' && result.empty() == false && result.back() == L'/')
				continue;

			result.push_back(character);
		}

		return result;
	}

	bool TryConvertFModelPath(const std::wstring& path, const std::filesystem::path& contentPath, std::wstring& outPath)
	{
		const std::wstring projectName = contentPath.parent_path().filename().wstring();
		if (projectName.empty())
			return false;

		std::wstring candidate = path;
		if (candidate.empty() == false && candidate.front() == L'/')
			candidate.erase(0, 1);

		const std::wstring prefix = ToLower(projectName + L"/Content");
		const std::wstring lowerCandidate = ToLower(candidate);
		if (lowerCandidate == prefix)
		{
			outPath = L"/Game";
			return true;
		}

		if (lowerCandidate.size() > prefix.size() &&
			lowerCandidate.compare(0, prefix.size(), prefix) == 0 &&
			lowerCandidate[prefix.size()] == L'/')
		{
			outPath = L"/Game/" + candidate.substr(prefix.size() + 1);
			return true;
		}

		return false;
	}

	bool HasUnsafeRelativeSegments(const std::wstring& relativePath)
	{
		if (relativePath.empty())
			return false;

		size_t start = 0;
		while (start <= relativePath.size())
		{
			size_t end = relativePath.find(L'/', start);
			if (end == std::wstring::npos)
				end = relativePath.size();

			const std::wstring segment = relativePath.substr(start, end - start);
			if (segment == L"." || segment == L".." || segment.find(L':') != std::wstring::npos)
				return true;

			if (end == relativePath.size())
				break;

			start = end + 1;
		}

		return false;
	}

	std::filesystem::path FindGameRoot(const std::filesystem::path& startPath)
	{
		std::filesystem::path current = startPath;
		for (int depth = 0; depth < 8 && current.empty() == false; depth++)
		{
			std::error_code errorCode;
			if (std::filesystem::is_directory(current / L"DeadByDaylight" / L"Content", errorCode) && !errorCode)
				return current;

			const std::filesystem::path parent = current.parent_path();
			if (parent == current)
				break;

			current = parent;
		}

		return std::filesystem::path();
	}

	SDK::UObject* GetAssetRegistryObject()
	{
		static SDK::UClass* registryImplClass = nullptr;
		if (registryImplClass == nullptr)
			registryImplClass = SDK::UObject::FindClassFast("AssetRegistryImpl");

		if (registryImplClass != nullptr && registryImplClass->ClassDefaultObject != nullptr)
			return registryImplClass->ClassDefaultObject;

		if (SDK::UAssetRegistryHelpers::GetDefaultObj() != nullptr)
		{
			SDK::TScriptInterface<SDK::IAssetRegistry> registry = SDK::UAssetRegistryHelpers::GetAssetRegistry();
			return registry.GetObjectRef();
		}

		return nullptr;
	}

	SDK::UClass* GetAssetRegistryInterfaceClass()
	{
		static SDK::UClass* assetRegistryClass = nullptr;
		if (assetRegistryClass == nullptr)
			assetRegistryClass = SDK::UObject::FindClassFast("AssetRegistry");

		return assetRegistryClass;
	}

	SDK::UFunction* GetAssetRegistryFunction(const char* functionName)
	{
		SDK::UClass* assetRegistryClass = GetAssetRegistryInterfaceClass();
		if (assetRegistryClass == nullptr)
			return nullptr;

		return assetRegistryClass->GetFunction("AssetRegistry", functionName);
	}

	void InvokeFunction(SDK::UObject* object, SDK::UFunction* function, void* parms)
	{
		const uint32_t functionFlags = function->FunctionFlags;
		function->FunctionFlags |= 0x400;

		object->ProcessEvent(function, parms);

		function->FunctionFlags = functionFlags;
	}
}





bool AssetRegistryAddons::ResolvePaths(HMODULE module, std::filesystem::path& outContentPath, std::filesystem::path& outConfigPath)
{
	const DWORD bufferSize = 32768;
	wchar_t moduleFileName[bufferSize] = {};
	DWORD length = GetModuleFileNameW(module, moduleFileName, bufferSize);
	if (length == 0 || length >= bufferSize)
		return false;

	std::filesystem::path gameRoot = FindGameRoot(std::filesystem::path(std::wstring(moduleFileName, length)).parent_path());
	if (gameRoot.empty())
	{
		wchar_t executableFileName[bufferSize] = {};
		length = GetModuleFileNameW(nullptr, executableFileName, bufferSize);
		if (length > 0 && length < bufferSize)
			gameRoot = FindGameRoot(std::filesystem::path(std::wstring(executableFileName, length)).parent_path());
	}

	if (gameRoot.empty())
		return false;

	outContentPath = gameRoot / L"DeadByDaylight" / L"Content";
	outConfigPath = outContentPath / L"AssetRegistryAddons.txt";
	return true;
}

bool AssetRegistryAddons::EnsureConfigFileExists(const std::filesystem::path& configPath, bool& outCreated)
{
	outCreated = false;

	std::error_code errorCode;
	if (std::filesystem::exists(configPath, errorCode) && !errorCode)
		return true;

	std::filesystem::create_directories(configPath.parent_path(), errorCode);

	HANDLE fileHandle = CreateFileW(configPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (fileHandle == INVALID_HANDLE_VALUE)
	{
		const DWORD error = GetLastError();
		if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
			return true;

		printf("[DBDAssetRegistry] Couldn't create config file \"%s\" (error %lu)\n", WideToUtf8(configPath.wstring()).c_str(), error);
		return false;
	}

	const DWORD templateSize = static_cast<DWORD>(std::strlen(configTemplate));
	DWORD written = 0;
	const BOOL writeResult = WriteFile(fileHandle, configTemplate, templateSize, &written, nullptr);
	CloseHandle(fileHandle);

	if (writeResult == FALSE || written != templateSize)
	{
		printf("[DBDAssetRegistry] Couldn't write the default config file \"%s\"\n", WideToUtf8(configPath.wstring()).c_str());
		return false;
	}

	outCreated = true;
	return true;
}

bool AssetRegistryAddons::ReadConfigFile(const std::filesystem::path& configPath, std::string& outContent)
{
	std::ifstream file(configPath, std::ios::binary);
	if (file.is_open() == false)
	{
		printf("[DBDAssetRegistry] Couldn't open config file \"%s\"\n", WideToUtf8(configPath.wstring()).c_str());
		return false;
	}

	outContent.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	if (file.bad())
	{
		printf("[DBDAssetRegistry] Couldn't read config file \"%s\"\n", WideToUtf8(configPath.wstring()).c_str());
		return false;
	}

	if (outContent.size() >= 3 &&
		static_cast<unsigned char>(outContent[0]) == 0xEF &&
		static_cast<unsigned char>(outContent[1]) == 0xBB &&
		static_cast<unsigned char>(outContent[2]) == 0xBF)
	{
		outContent.erase(0, 3);
	}

	return true;
}

void AssetRegistryAddons::ParseConfigFile(const std::string& content, const std::filesystem::path& contentPath)
{
	std::set<std::wstring> seenEntries;

	size_t lineStart = 0;
	int lineNumber = 0;
	while (lineStart <= content.size())
	{
		size_t lineEnd = content.find('\n', lineStart);
		if (lineEnd == std::string::npos)
			lineEnd = content.size();

		std::string line = content.substr(lineStart, lineEnd - lineStart);
		if (line.empty() == false && line.back() == '\r')
			line.pop_back();

		lineNumber++;

		line = TrimAscii(line);
		if (line.empty() ||
			line[0] == '#' ||
			line[0] == ';' ||
			(line.size() >= 2 && line[0] == '/' && line[1] == '/'))
		{
			if (lineEnd == content.size())
				break;

			lineStart = lineEnd + 1;
			continue;
		}

		std::wstring wideLine;
		if (Utf8ToWide(line, wideLine) == false)
		{
			printf("[DBDAssetRegistry] Line %d: ignoring invalid UTF-8 text\n", lineNumber);

			if (lineEnd == content.size())
				break;

			lineStart = lineEnd + 1;
			continue;
		}

		std::wstring path = NormalizeVirtualPath(wideLine);
		const std::wstring originalPath = path;
		bool convertedFromFModel = false;

		std::wstring convertedPath;
		if (TryConvertFModelPath(path, contentPath, convertedPath))
		{
			path = NormalizeVirtualPath(convertedPath);
			convertedFromFModel = true;
		}

		const bool hasTrailingSlash = path.empty() == false && path.back() == L'/';

		std::wstring trimmedPath = path;
		while (trimmedPath.size() > 1 && trimmedPath.back() == L'/')
			trimmedPath.pop_back();

		if (trimmedPath.size() < 5 ||
			trimmedPath.compare(0, 5, L"/Game") != 0 ||
			(trimmedPath.size() > 5 && trimmedPath[5] != L'/'))
		{
			printf("[DBDAssetRegistry] Line %d: ignoring path outside /Game/: \"%s\"\n", lineNumber, WideToUtf8(trimmedPath).c_str());

			if (lineEnd == content.size())
				break;

			lineStart = lineEnd + 1;
			continue;
		}

		const std::wstring relativePath = trimmedPath.size() > 6 ? trimmedPath.substr(6) : std::wstring();
		if (HasUnsafeRelativeSegments(relativePath))
		{
			printf("[DBDAssetRegistry] Line %d: ignoring unsafe path: \"%s\"\n", lineNumber, WideToUtf8(trimmedPath).c_str());

			if (lineEnd == content.size())
				break;

			lineStart = lineEnd + 1;
			continue;
		}

		const size_t lastSlash = trimmedPath.find_last_of(L'/');
		const std::wstring lastSegment = lastSlash == std::wstring::npos ? trimmedPath : trimmedPath.substr(lastSlash + 1);

		bool isFile = false;
		std::wstring extension;
		if (hasTrailingSlash == false)
		{
			if (EndsWithIgnoreCase(lastSegment, L".uasset"))
			{
				isFile = true;
				extension = lastSegment.substr(lastSegment.size() - 7);
			}
			else if (EndsWithIgnoreCase(lastSegment, L".umap"))
			{
				isFile = true;
				extension = lastSegment.substr(lastSegment.size() - 5);
			}
			else if (lastSegment.find(L'.') != std::wstring::npos)
			{
				printf("[DBDAssetRegistry] Line %d: ignoring \"%s\" (use a .uasset/.umap file path or a folder path)\n", lineNumber, WideToUtf8(trimmedPath).c_str());

				if (lineEnd == content.size())
					break;

				lineStart = lineEnd + 1;
				continue;
			}
		}

		if (isFile && (lastSegment.size() == extension.size() || trimmedPath.size() <= 6))
		{
			printf("[DBDAssetRegistry] Line %d: ignoring incomplete file path: \"%s\"\n", lineNumber, WideToUtf8(trimmedPath).c_str());

			if (lineEnd == content.size())
				break;

			lineStart = lineEnd + 1;
			continue;
		}

		const std::wstring entryKey = (isFile ? L"F:" : L"D:") + ToLower(trimmedPath);
		if (seenEntries.insert(entryKey).second == false)
		{
			printf("[DBDAssetRegistry] Line %d: ignoring duplicate entry: \"%s\"\n", lineNumber, WideToUtf8(trimmedPath).c_str());

			if (lineEnd == content.size())
				break;

			lineStart = lineEnd + 1;
			continue;
		}

		Entry entry;
		entry.isFolder = isFile == false;
		entry.convertedFromFModel = convertedFromFModel;
		entry.lineNumber = lineNumber;
		entry.originalPath = originalPath;
		entry.virtualPath = trimmedPath;
		entry.packagePath = isFile ? trimmedPath.substr(0, trimmedPath.size() - extension.size()) : trimmedPath;

		if (isFile)
		{
			const std::wstring fileRelativePath = trimmedPath.substr(6);
			std::filesystem::path physicalPath = contentPath / std::filesystem::path(fileRelativePath);
			physicalPath.make_preferred();
			entry.physicalPath = physicalPath.wstring();

			printf("[DBDAssetRegistry] Line %d: file \"%s\" -> \"%s\"\n", lineNumber, WideToUtf8(entry.virtualPath).c_str(), WideToUtf8(entry.physicalPath).c_str());
		}
		else
		{
			printf("[DBDAssetRegistry] Line %d: folder \"%s\"\n", lineNumber, WideToUtf8(entry.virtualPath).c_str());
		}

		if (ContainsTiledMapsCompletedFolder(entry.virtualPath))
			requiresMapLibraryRefresh = true;

		entries.push_back(std::move(entry));

		if (lineEnd == content.size())
			break;

		lineStart = lineEnd + 1;
	}
}

bool AssetRegistryAddons::ScanFile(SDK::UObject* registryObject, const std::wstring& physicalPath)
{
	SDK::UFunction* function = GetAssetRegistryFunction("ScanFilesSynchronous");
	if (function == nullptr)
		return false;

	SDK::FString pathString(physicalPath.c_str());
	SDK::TArray<SDK::FString> filePaths(&pathString, 1, 1);

	SDK::Params::AssetRegistry_ScanFilesSynchronous parms{};
	parms.InFilePaths = filePaths;
	parms.bForceRescan = true;

	InvokeFunction(registryObject, function, &parms);
	return true;
}

bool AssetRegistryAddons::ScanFolder(SDK::UObject* registryObject, const std::wstring& folderPath)
{
	SDK::UFunction* function = GetAssetRegistryFunction("ScanPathsSynchronous");
	if (function == nullptr)
		return false;

	SDK::FString pathString(folderPath.c_str());
	SDK::TArray<SDK::FString> folderPaths(&pathString, 1, 1);

	SDK::Params::AssetRegistry_ScanPathsSynchronous parms{};
	parms.InPaths = folderPaths;
	parms.bForceRescan = true;

	InvokeFunction(registryObject, function, &parms);
	return true;
}

int AssetRegistryAddons::CountAssets(SDK::UObject* registryObject, const std::wstring& packagePath, bool isFolder)
{
	const SDK::FName packageName = SDK::UKismetStringLibrary::Conv_StringToName(SDK::FString(packagePath.c_str()));

	if (isFolder == false)
	{
		SDK::UFunction* function = GetAssetRegistryFunction("GetAssetsByPackageName");
		if (function == nullptr)
			return -1;

		SDK::Params::AssetRegistry_GetAssetsByPackageName parms{};
		parms.PackageName = packageName;
		parms.bIncludeOnlyOnDiskAssets = false;

		InvokeFunction(registryObject, function, &parms);
		return parms.OutAssetData.Num();
	}

	SDK::UFunction* function = GetAssetRegistryFunction("GetAssetsByPath");
	if (function == nullptr)
		return -1;

	SDK::Params::AssetRegistry_GetAssetsByPath parms{};
	parms.PackagePath = packageName;
	parms.bRecursive = true;
	parms.bIncludeOnlyOnDiskAssets = false;

	InvokeFunction(registryObject, function, &parms);
	return parms.OutAssetData.Num();
}

void AssetRegistryAddons::BuildTileAssetCache(SDK::UObject* registryObject)
{
	tileAssetCaches.clear();

	if (registryObject == nullptr)
		return;

	if (tileBaseClass == nullptr)
		tileBaseClass = SDK::ATile::StaticClass();

	if (tileBaseClass == nullptr)
	{
		printf("[DBDAssetRegistry] Couldn't resolve ATile class, skipping tile asset cache so non-tile assets aren't injected\n");
		return;
	}

	if (SDK::UAssetRegistryHelpers::GetDefaultObj() == nullptr)
	{
		printf("[DBDAssetRegistry] Couldn't resolve AssetRegistryHelpers, skipping tile asset cache\n");
		return;
	}

	SDK::UFunction* function = GetAssetRegistryFunction("GetAssetsByPath");
	if (function == nullptr)
	{
		printf("[DBDAssetRegistry] Couldn't resolve AssetRegistry.GetAssetsByPath, scanned tile blueprints won't be injected into UObjectLibrary\n");
		return;
	}

	int totalAssets = 0;
	int totalSkipped = 0;
	for (const Entry& entry : entries)
	{
		if (entry.isFolder == false)
			continue;

		const std::wstring lowerPath = ToLower(entry.virtualPath);
		if (lowerPath.rfind(L"/game/blueprints/tiles/", 0) != 0)
			continue;

		SDK::Params::AssetRegistry_GetAssetsByPath parms{};
		parms.PackagePath = SDK::UKismetStringLibrary::Conv_StringToName(SDK::FString(entry.virtualPath.c_str()));
		parms.bRecursive = true;
		parms.bIncludeOnlyOnDiskAssets = false;
		InvokeFunction(registryObject, function, &parms);

		RawFAssetDataArray* raw = reinterpret_cast<RawFAssetDataArray*>(&parms.OutAssetData);
		if (raw->data == nullptr || raw->count <= 0)
			continue;

		TileAssetCache cache;
		std::set<std::string> loggedSkippedPackages;
		int skippedCount = 0;
		for (int index = 0; index < raw->count; index++)
		{
			const SDK::FAssetData* source = raw->data + index;
			SDK::UClass* assetClass = SDK::UAssetRegistryHelpers::GetClass(*source);
			if (assetClass != nullptr && assetClass->IsSubclassOf(tileBaseClass))
			{
				cache.entries.push_back(source);
				continue;
			}

			skippedCount++;
			const std::string packageName = source->PackageName.GetRawString();
			if (loggedSkippedPackages.insert(packageName).second)
			{
				const std::string assetName = source->AssetName.ToString();
				const std::string className = assetClass != nullptr ? assetClass->GetName() : std::string("<null>");
				printf("[DBDAssetRegistry] Skipping non-tile asset \"%s/%s\" (class \"%s\")\n",
					packageName.c_str(), assetName.c_str(), className.c_str());
			}
		}

		totalSkipped += skippedCount;
		if (cache.entries.empty())
		{
			printf("[DBDAssetRegistry] No tile assets in \"%s\" (%d non-tile entry/entries skipped)\n", WideToUtf8(entry.virtualPath).c_str(), skippedCount);
			continue;
		}

		const size_t tileCount = cache.entries.size();
		tileAssetCaches.push_back(std::move(cache));
		totalAssets += static_cast<int>(tileCount);

		printf("[DBDAssetRegistry] Cached %zu tile asset(s) from \"%s\" for UObjectLibrary injection (%d non-tile entry/entries skipped)\n", tileCount, WideToUtf8(entry.virtualPath).c_str(), skippedCount);
	}

	printf("[DBDAssetRegistry] Tile asset cache: %d package(s) in %zu folder(s), %d non-tile entry/entries skipped\n", totalAssets, tileAssetCaches.size(), totalSkipped);
}

bool AssetRegistryAddons::InstallTileLibraryHook()
{
	if (isTileLibraryHookInstalled)
		return true;

	if (tileAssetCaches.empty())
	{
		printf("[DBDAssetRegistry] No scanned tile folders in config, UObjectLibrary hook isn't needed\n");
		return false;
	}

	SDK::UClass* libraryClass = SDK::UObject::FindClassFast("ObjectLibrary");
	SDK::UObject* libraryDefaultObject = libraryClass != nullptr ? libraryClass->ClassDefaultObject : nullptr;
	if (libraryDefaultObject == nullptr)
	{
		printf("[DBDAssetRegistry] Couldn't resolve UObjectLibrary class/default object, scanned tile blueprints won't load\n");
		return false;
	}

	void** vtable = *reinterpret_cast<void***>(libraryDefaultObject);
	getAssetDataListTarget = vtable != nullptr ? vtable[UObjectLibraryGetAssetDataListVtableOffset / sizeof(void*)] : nullptr;
	tileBaseClass = SDK::ATile::StaticClass();

	if (getAssetDataListTarget == nullptr || tileBaseClass == nullptr)
	{
		printf("[DBDAssetRegistry] Couldn't resolve UObjectLibrary::GetAssetDataList (target 0x%p, tile class 0x%p)\n", getAssetDataListTarget, static_cast<void*>(tileBaseClass));
		return false;
	}

	MH_STATUS initStatus = MH_Initialize();
	const bool isHooked =
		(initStatus == MH_OK || initStatus == MH_ERROR_ALREADY_INITIALIZED) &&
		MH_CreateHook(getAssetDataListTarget, reinterpret_cast<void*>(&HookGetAssetDataList), &originalGetAssetDataList) == MH_OK &&
		MH_EnableHook(getAssetDataListTarget) == MH_OK;

	if (isHooked == false)
	{
		printf("[DBDAssetRegistry] Failed to hook UObjectLibrary::GetAssetDataList at 0x%p (MH_Initialize: %d)\n", getAssetDataListTarget, static_cast<int>(initStatus));
		return false;
	}

	isTileLibraryHookInstalled = true;
	printf("[DBDAssetRegistry] Hooked UObjectLibrary::GetAssetDataList at 0x%p, scanned tile blueprints will be appended for tile libraries\n", getAssetDataListTarget);
	return true;
}

void __fastcall AssetRegistryAddons::HookGetAssetDataList(SDK::UObjectLibrary* library, SDK::TArray<SDK::FAssetData>* outAssetData)
{
	using GetAssetDataListFn = void(__fastcall*)(SDK::UObjectLibrary*, SDK::TArray<SDK::FAssetData>*);
	GetAssetDataListFn original = reinterpret_cast<GetAssetDataListFn>(originalGetAssetDataList);
	if (original != nullptr)
		original(library, outAssetData);

	if (library == nullptr || outAssetData == nullptr || original == nullptr)
		return;

	/* Only blueprint-based libraries whose base class is ATile (or a subclass) are tile libraries. */
	if (library->bHasBlueprintClasses == false || library->ObjectBaseClass == nullptr)
		return;

	if (tileBaseClass != nullptr && library->ObjectBaseClass->IsSubclassOf(tileBaseClass) == false)
		return;

	RawFAssetDataArray* out = reinterpret_cast<RawFAssetDataArray*>(outAssetData);
	const uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandle(nullptr));
	auto reallocMemory = reinterpret_cast<void*(__fastcall*)(void*, size_t, int)>(imageBase + FMemoryReallocRva);
	auto copyAssetData = reinterpret_cast<void(__fastcall*)(void*, const void*)>(imageBase + FAssetDataCopyCtorRva);

	int appendedCount = 0;
	for (const TileAssetCache& cache : tileAssetCaches)
	{
		for (const SDK::FAssetData* source : cache.entries)
		{
			if (source == nullptr)
				continue;

			bool alreadyPresent = false;
			for (int existingIndex = 0; existingIndex < out->count; existingIndex++)
			{
				const SDK::FAssetData* existing = out->data + existingIndex;
				if (existing->PackageName == source->PackageName && existing->AssetName == source->AssetName)
				{
					alreadyPresent = true;
					break;
				}
			}

			if (alreadyPresent)
				continue;

			if (out->count >= out->capacity)
			{
				int newCapacity = out->capacity > 0 ? out->capacity * 2 : 16;
				if (newCapacity < out->count + 1)
					newCapacity = out->count + 1;

				void* newData = reallocMemory(out->data, static_cast<size_t>(newCapacity) * sizeof(SDK::FAssetData), alignof(SDK::FAssetData));
				if (newData == nullptr)
				{
					printf("[DBDAssetRegistry] FMemory::Realloc failed while appending tile asset(s) to UObjectLibrary\n");
					break;
				}

				out->data = reinterpret_cast<SDK::FAssetData*>(newData);
				out->capacity = newCapacity;
			}

			copyAssetData(reinterpret_cast<uint8_t*>(out->data) + static_cast<size_t>(out->count) * sizeof(SDK::FAssetData), source);
			out->count++;
			appendedCount++;
		}
	}

	if (appendedCount > 0 && hasLoggedTileInjection == false)
	{
		hasLoggedTileInjection = true;
		printf("[DBDAssetRegistry] Injected %d scanned tile asset(s) into UObjectLibrary::GetAssetDataList (library 0x%p, base class \"%s\")\n",
			appendedCount, static_cast<void*>(library), library->ObjectBaseClass->GetName().c_str());
		fflush(stdout);
	}
}

bool AssetRegistryAddons::ApplyEntries(SDK::UObject* registryObject)
{
	for (const Entry& entry : entries)
	{
		if (entry.convertedFromFModel)
			printf("[DBDAssetRegistry] Line %d: path \"%s\" was in FModel format and was converted to \"%s\"\n", entry.lineNumber, WideToUtf8(entry.originalPath).c_str(), WideToUtf8(entry.virtualPath).c_str());

		const ULONGLONG startTick = GetTickCount64();
		bool scanStarted = false;

		if (entry.isFolder)
		{
			printf("[DBDAssetRegistry] Scanning folder \"%s\"\n", WideToUtf8(entry.virtualPath).c_str());
			scanStarted = ScanFolder(registryObject, entry.virtualPath);
		}
		else
		{
			printf("[DBDAssetRegistry] Scanning file \"%s\" (resolved to \"%s\")\n", WideToUtf8(entry.virtualPath).c_str(), WideToUtf8(entry.physicalPath).c_str());
			scanStarted = ScanFile(registryObject, entry.physicalPath);
		}

		if (scanStarted == false)
		{
			printf("[DBDAssetRegistry] Required AssetRegistry scan function wasn't found\n");
			return false;
		}

		const ULONGLONG elapsedMs = GetTickCount64() - startTick;
		const int foundCount = CountAssets(registryObject, entry.packagePath, entry.isFolder);
		const char* entryType = entry.isFolder ? "Folder" : "File";
		const std::string virtualPathUtf8 = WideToUtf8(entry.virtualPath);

		if (foundCount > 0)
			printf("[DBDAssetRegistry] %s \"%s\" scanned in %llu ms, %d asset(s) found in AssetRegistry\n", entryType, virtualPathUtf8.c_str(), static_cast<unsigned long long>(elapsedMs), foundCount);
		else if (foundCount == 0)
			printf("[DBDAssetRegistry] %s \"%s\" scanned in %llu ms, but no assets were found in AssetRegistry\n", entryType, virtualPathUtf8.c_str(), static_cast<unsigned long long>(elapsedMs));
		else
			printf("[DBDAssetRegistry] %s \"%s\" scanned in %llu ms (couldn't query AssetRegistry for verification)\n", entryType, virtualPathUtf8.c_str(), static_cast<unsigned long long>(elapsedMs));

		fflush(stdout);
	}

	return true;
}

void AssetRegistryAddons::ResetMapLibraryCache()
{
	SDK::UWorld* world = SDK::UWorld::GetWorld();
	SDK::UDBDGameInstance* gameInstance = world != nullptr ? static_cast<SDK::UDBDGameInstance*>(world->OwningGameInstance) : nullptr;
	SDK::UContentScheduleManager* contentScheduleManager = gameInstance != nullptr ? gameInstance->ContentScheduleManager : nullptr;

	if (contentScheduleManager == nullptr)
	{
		printf("[DBDAssetRegistry] ContentScheduleManager isn't created yet, no cached map library to reset; it will load the updated AssetRegistry when it is created\n");
		return;
	}

	/*
		ContentScheduleManager keeps a cached theme record map (+0x48) built from the AssetRegistry's
		TiledMaps/Completed assets, and GetAvailableMaps reuses it whenever it is non-empty. Clearing
		_availableMapLibrary alone doesn't rebuild that map, so maps scanned after startup would stay
		missing from the map-selection list. Call the game's own refresh routine, which clears and
		reloads _availableMapLibrary from the updated AssetRegistry and rebuilds the theme record map.
	*/
	using RefreshThemeRecordFn = bool(__fastcall*)(void*);
	const uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandle(nullptr));
	auto refreshThemeRecord = reinterpret_cast<RefreshThemeRecordFn>(imageBase + ContentScheduleManagerRefreshThemeRecordRva);
	const bool refreshed = refreshThemeRecord(contentScheduleManager);

	printf("[DBDAssetRegistry] Refreshed ContentScheduleManager theme record map from AssetRegistry (manager 0x%p, result %s)\n",
		static_cast<void*>(contentScheduleManager), refreshed ? "true" : "false");
}

void AssetRegistryAddons::Update()
{
	if (isApplied == false)
	{
		SDK::UObject* registryObject = GetAssetRegistryObject();
		if (registryObject == nullptr)
		{
			if (hasLoggedWaitingForRegistry == false)
			{
				printf("[DBDAssetRegistry] Waiting for AssetRegistry to become available...\n");
				hasLoggedWaitingForRegistry = true;
			}
			return;
		}

		printf("[DBDAssetRegistry] AssetRegistry is available (object 0x%p)\n", static_cast<void*>(registryObject));

		if (ApplyEntries(registryObject) == false)
		{
			printf("[DBDAssetRegistry] Stopped because the AssetRegistry functions couldn't be resolved\n");
		}
		else
		{
			BuildTileAssetCache(registryObject);
			InstallTileLibraryHook();
		}

		isApplied = true;
		fflush(stdout);
	}

	if (requiresMapLibraryRefresh && isMapLibraryCacheReset == false)
	{
		ResetMapLibraryCache();
		isMapLibraryCacheReset = true;
		fflush(stdout);
	}
}





void AssetRegistryAddons::Init(HMODULE module)
{
	printf("[DBDAssetRegistry] Starting initialization sequence...\n");

	if (ResolvePaths(module, gameContentPath, configFilePath) == false)
	{
		printf("[DBDAssetRegistry] Couldn't resolve the game content path from the ASI module location, nothing to do\n");
		fflush(stdout);
		return;
	}

	printf("[DBDAssetRegistry] Config file: %s\n", WideToUtf8(configFilePath.wstring()).c_str());

	bool created = false;
	if (EnsureConfigFileExists(configFilePath, created) == false)
	{
		printf("[DBDAssetRegistry] Couldn't access the config file, nothing to do\n");
		fflush(stdout);
		return;
	}

	printf("[DBDAssetRegistry] %s config file\n", created ? "Created default" : "Reading existing");

	std::string content;
	if (ReadConfigFile(configFilePath, content) == false)
	{
		printf("[DBDAssetRegistry] Couldn't read the config file, nothing to do\n");
		fflush(stdout);
		return;
	}

	entries.clear();
	requiresMapLibraryRefresh = false;
	ParseConfigFile(content, gameContentPath);
	printf("[DBDAssetRegistry] Parsed %zu entry/entries\n", entries.size());
	if (requiresMapLibraryRefresh)
		printf("[DBDAssetRegistry] TiledMaps/Completed entry detected, ContentScheduleManager map cache will be refreshed after scanning\n");
	fflush(stdout);

	if (entries.empty())
	{
		printf("[DBDAssetRegistry] No entries to scan, nothing to do\n");
		fflush(stdout);
		return;
	}

	while (Utilities::Game::IsInitialized() == false)
		Sleep(10);

	printf("[DBDAssetRegistry] Game is initialized, hooking the game thread...\n");
	fflush(stdout);
	if (GameThread::Install(Update, updateIntervalMs) == false)
	{
		printf("[DBDAssetRegistry] Couldn't hook the game thread, entries won't be scanned\n");
		fflush(stdout);
	}
}

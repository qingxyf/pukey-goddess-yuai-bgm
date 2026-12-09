#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <set>
#include <string>
#include <vector>

// ============================================================================
// Universal Lightweight version.dll ASI Loader + Chainloader
// - Forwards all 17 version.dll exports to version_chain.dll (if present)
//   or C:\Windows\System32\version.dll
// - Loads all *.asi plugins in the same directory and .\plugins\
// ============================================================================
extern "C" {
    void* g_Orig_GetFileVersionInfoA = nullptr;
    void* g_Orig_GetFileVersionInfoByHandle = nullptr;
    void* g_Orig_GetFileVersionInfoExA = nullptr;
    void* g_Orig_GetFileVersionInfoExW = nullptr;
    void* g_Orig_GetFileVersionInfoSizeA = nullptr;
    void* g_Orig_GetFileVersionInfoSizeExA = nullptr;
    void* g_Orig_GetFileVersionInfoSizeExW = nullptr;
    void* g_Orig_GetFileVersionInfoSizeW = nullptr;
    void* g_Orig_GetFileVersionInfoW = nullptr;
    void* g_Orig_VerFindFileA = nullptr;
    void* g_Orig_VerFindFileW = nullptr;
    void* g_Orig_VerInstallFileA = nullptr;
    void* g_Orig_VerInstallFileW = nullptr;
    void* g_Orig_VerLanguageNameA = nullptr;
    void* g_Orig_VerLanguageNameW = nullptr;
    void* g_Orig_VerQueryValueA = nullptr;
    void* g_Orig_VerQueryValueW = nullptr;
}

static HMODULE g_SelfModule = nullptr;
static HMODULE g_RealVersionDll = nullptr;
static std::vector<HMODULE> g_LoadedPlugins;

static std::wstring GetModuleDirectory(HMODULE mod) {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(mod, buf, MAX_PATH);
    std::wstring full(buf);
    size_t pos = full.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : full.substr(0, pos);
}

static bool InitRealVersionDll() {
    std::wstring selfDir = GetModuleDirectory(g_SelfModule);

    // Optional chainload: if user renamed another version.dll mod to version_chain.dll, forward to it
    std::wstring chainPath = selfDir + L"\\version_chain.dll";
    if (GetFileAttributesW(chainPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        g_RealVersionDll = LoadLibraryW(chainPath.c_str());
    }

    if (!g_RealVersionDll) {
        wchar_t sysDir[MAX_PATH]{};
        if (GetSystemDirectoryW(sysDir, MAX_PATH) == 0) {
            return false;
        }
        std::wstring sysPath = std::wstring(sysDir) + L"\\version.dll";
        g_RealVersionDll = LoadLibraryW(sysPath.c_str());
    }

    if (!g_RealVersionDll) {
        return false;
    }

#define RESOLVE_VER(name) g_Orig_##name = reinterpret_cast<void*>(GetProcAddress(g_RealVersionDll, #name))
    RESOLVE_VER(GetFileVersionInfoA);
    RESOLVE_VER(GetFileVersionInfoByHandle);
    RESOLVE_VER(GetFileVersionInfoExA);
    RESOLVE_VER(GetFileVersionInfoExW);
    RESOLVE_VER(GetFileVersionInfoSizeA);
    RESOLVE_VER(GetFileVersionInfoSizeExA);
    RESOLVE_VER(GetFileVersionInfoSizeExW);
    RESOLVE_VER(GetFileVersionInfoSizeW);
    RESOLVE_VER(GetFileVersionInfoW);
    RESOLVE_VER(VerFindFileA);
    RESOLVE_VER(VerFindFileW);
    RESOLVE_VER(VerInstallFileA);
    RESOLVE_VER(VerInstallFileW);
    RESOLVE_VER(VerLanguageNameA);
    RESOLVE_VER(VerLanguageNameW);
    RESOLVE_VER(VerQueryValueA);
    RESOLVE_VER(VerQueryValueW);
#undef RESOLVE_VER
    return true;
}

static void LoadAsiFromDir(const std::wstring& dir, std::set<std::wstring>& loadedLower) {
    WIN32_FIND_DATAW fd{};
    std::wstring pattern = dir + L"\\*.asi";
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }
        std::wstring fullPath = dir + L"\\" + fd.cFileName;
        std::wstring key = fullPath;
        std::transform(key.begin(), key.end(), key.begin(), ::towlower);
        if (loadedLower.count(key)) {
            continue;
        }
        loadedLower.insert(key);

        HMODULE hPlugin = LoadLibraryW(fullPath.c_str());
        if (hPlugin) {
            g_LoadedPlugins.push_back(hPlugin);
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
}

static DWORD WINAPI LoaderThread(LPVOID) {
    std::wstring selfDir = GetModuleDirectory(g_SelfModule);
    std::set<std::wstring> loaded;
    LoadAsiFromDir(selfDir, loaded);
    LoadAsiFromDir(selfDir + L"\\plugins", loaded);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_SelfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        if (!InitRealVersionDll()) {
            return FALSE;
        }
        HANDLE hThread = CreateThread(nullptr, 0, LoaderThread, nullptr, 0, nullptr);
        if (hThread) {
            CloseHandle(hThread);
        }
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH && lpReserved == nullptr) {
        for (auto it = g_LoadedPlugins.rbegin(); it != g_LoadedPlugins.rend(); ++it) {
            if (*it) {
                FreeLibrary(*it);
            }
        }
        g_LoadedPlugins.clear();
        if (g_RealVersionDll) {
            FreeLibrary(g_RealVersionDll);
            g_RealVersionDll = nullptr;
        }
    }
    return TRUE;
}

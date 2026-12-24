#include "setup_win.hpp"
#include "display_win.hpp"

#include <shellapi.h>
#include <cstdio>
#include <string>
#include <vector>

static std::wstring modulePath() {
    std::vector<wchar_t> buf(32768);
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
    if (n == 0 || n >= buf.size())
        return {};
    return std::wstring(buf.data(), n);
}

static std::wstring dirName(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : path.substr(0, pos);
}

static std::wstring joinPath(const std::wstring& a, const std::wstring& b) {
    if (a.empty())
        return b;
    wchar_t last = a[a.size() - 1];
    if (last == L'\\' || last == L'/')
        return a + b;
    return a + L"\\" + b;
}

static bool fileExists(const std::wstring& path) {
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static std::wstring quoteArg(const std::wstring& arg) {
    return L"\"" + arg + L"\"";
}

static std::wstring findSetupScript(const std::wstring& exeDir) {
    std::vector<std::wstring> candidates;
    candidates.push_back(joinPath(exeDir, L"setup.ps1"));
    std::wstring parent = dirName(exeDir);
    if (!parent.empty() && parent != exeDir)
        candidates.push_back(joinPath(parent, L"setup.ps1"));
    std::wstring grandparent = dirName(parent);
    if (!grandparent.empty() && grandparent != parent)
        candidates.push_back(joinPath(grandparent, L"setup.ps1"));
    for (const auto& c : candidates) {
        if (fileExists(c))
            return c;
    }
    return {};
}

static bool runProcessAndWait(const std::wstring& application,
                              const std::wstring& commandLine,
                              const std::wstring& workingDir,
                              DWORD flags, DWORD& exitCode) {
    std::vector<wchar_t> cmd(commandLine.begin(), commandLine.end());
    cmd.push_back(L'\0');

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(application.empty() ? nullptr : application.c_str(),
                             cmd.data(), nullptr, nullptr, TRUE, flags, nullptr,
                             workingDir.empty() ? nullptr : workingDir.c_str(),
                             &si, &pi);
    if (!ok) {
        std::fprintf(stderr, "[setup] Could not start process (error %lu).\n",
                     (unsigned long)GetLastError());
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    exitCode = code;
    return true;
}

static int runSetupScriptBlocking() {
    std::wstring exe = modulePath();
    if (exe.empty()) {
        std::fprintf(stderr, "[setup] Could not determine executable path.\n");
        return 1;
    }
    std::wstring exeDir = dirName(exe);
    std::wstring script = findSetupScript(exeDir);
    if (script.empty()) {
        std::fprintf(stderr, "[setup] setup.ps1 was not found next to Switch2Display.exe.\n");
        return 1;
    }

    wchar_t sysDir[MAX_PATH] = {};
    std::wstring powershell = L"powershell.exe";
    if (GetSystemDirectoryW(sysDir, MAX_PATH)) {
        std::wstring candidate = joinPath(sysDir, L"WindowsPowerShell\\v1.0\\powershell.exe");
        if (fileExists(candidate))
            powershell = candidate;
    }

    std::wstring cmd = quoteArg(powershell) +
        L" -NoProfile -ExecutionPolicy Bypass -File " + quoteArg(script);
    DWORD code = 1;
    if (!runProcessAndWait(powershell, cmd, exeDir, 0, code))
        return 1;
    return (int)code;
}

bool setupIsElevated() {
    BOOL elevated = FALSE;
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION te = {};
        DWORD size = 0;
        if (GetTokenInformation(token, TokenElevation, &te, sizeof(te), &size))
            elevated = te.TokenIsElevated;
        CloseHandle(token);
    }
    return elevated != FALSE;
}

bool launchSetupExternalElevatedAndWait(DWORD& exitCode, bool pauseChild) {
    std::wstring exe = modulePath();
    if (exe.empty()) {
        std::fprintf(stderr, "[setup] Could not determine executable path.\n");
        return false;
    }
    std::wstring exeDir = dirName(exe);
    const std::wstring params = pauseChild ? L"--setup --elevated --pause" : L"--setup --elevated";

    if (setupIsElevated()) {
        std::wstring cmd = quoteArg(exe) + L" " + params;
        return runProcessAndWait(exe, cmd, exeDir, CREATE_NEW_CONSOLE, exitCode);
    }

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = params.c_str();
    sei.lpDirectory = exeDir.empty() ? nullptr : exeDir.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        DWORD err = GetLastError();
        if (err == ERROR_CANCELLED)
            std::fprintf(stderr, "[setup] Administrator permission was cancelled.\n");
        else
            std::fprintf(stderr, "[setup] Could not start elevated setup (error %lu).\n",
                         (unsigned long)err);
        return false;
    }
    if (!sei.hProcess) {
        std::fprintf(stderr, "[setup] Elevated setup did not start.\n");
        return false;
    }
    WaitForSingleObject(sei.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    exitCode = code;
    return true;
}

int runSetupMode() {
    auto saved_modes = capturePhysicalDisplayModes();
    int rc = 1;
    if (setupIsElevated()) {
        rc = runSetupScriptBlocking();
    } else {
        DWORD code = 1;
        if (launchSetupExternalElevatedAndWait(code, true))
            rc = (int)code;
    }
    Sleep(300);
    restorePhysicalDisplayModes(saved_modes, "after setup");
    return rc;
}

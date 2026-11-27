#include <windows.h>
#include <iostream>
#include <string>
#include <random>
#include <iphlpapi.h>
#include <winreg.h>
#pragma comment(lib, "iphlpapi.lib")

#define IOCTL_SET_DISK_SERIAL   CTL_CODE(FILE_DEVICE_UNKNOWN,0x801,METHOD_BUFFERED,FILE_ANY_ACCESS)
#define IOCTL_SET_VOLUME_SERIAL CTL_CODE(FILE_DEVICE_UNKNOWN,0x802,METHOD_BUFFERED,FILE_ANY_ACCESS)

struct SET_SERIAL_REQ { wchar_t Serial[64]; };

// ─── Generators ──────────────────────────────────────────────────────
std::string GenerateRandomHex(int len) {
    static const char hex[] = "0123456789ABCDEF";
    std::string result;
    std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<> dist(0, 15);
    for (int i = 0; i < len; i++) result += hex[dist(rng)];
    return result;
}

std::string GenerateFakeSerial() {
    return GenerateRandomHex(4) + "-" + GenerateRandomHex(4) + "-" +
           GenerateRandomHex(4) + "-" + GenerateRandomHex(4);
}

std::string GenerateFakeMac() {
    std::string mac;
    std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<> dist(0, 255);
    for (int i = 0; i < 6; i++) {
        char buf[3];
        int byte = dist(rng);
        if (i == 0) byte = (byte & 0xFE) | 0x02;
        snprintf(buf, sizeof(buf), "%02X", byte);
        mac += buf;
        if (i < 5) mac += ":";
    }
    return mac;
}

std::string GenerateFakeGUID() {
    return "{" + GenerateRandomHex(8) + "-" + GenerateRandomHex(4) + "-" +
           GenerateRandomHex(4) + "-" + GenerateRandomHex(4) + "-" +
           GenerateRandomHex(12) + "}";
}

// ─── Registry ────────────────────────────────────────────────────────
bool SpoofRegistryValue(HKEY hive, const wchar_t* path,
                        const wchar_t* valueName, const std::wstring& newVal) {
    HKEY hKey;
    if (RegOpenKeyExW(hive, path, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
        return false;
    bool ok = RegSetValueExW(hKey, valueName, 0, REG_SZ,
        (const BYTE*)newVal.c_str(),
        (DWORD)((newVal.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(hKey);
    return ok;
}

// ─── MAC ─────────────────────────────────────────────────────────────
void SpoofMacAddress(const std::string& fakeMac) {
    const wchar_t* adapterBase =
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4D36E972-E325-11CE-BFC1-08002BE10318}";
    HKEY hBase;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, adapterBase, 0, KEY_READ, &hBase) != ERROR_SUCCESS) return;
    wchar_t subkey[256];
    DWORD idx = 0;
    while (RegEnumKeyW(hBase, idx++, subkey, 256) == ERROR_SUCCESS) {
        HKEY hSub;
        std::wstring fullPath = std::wstring(adapterBase) + L"\\" + subkey;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, fullPath.c_str(), 0,
                          KEY_READ | KEY_SET_VALUE, &hSub) == ERROR_SUCCESS) {
            wchar_t desc[256] = {};
            DWORD sz = sizeof(desc);
            if (RegQueryValueExW(hSub, L"DriverDesc", nullptr, nullptr,
                                 (BYTE*)desc, &sz) == ERROR_SUCCESS) {
                std::wstring cleanMac;
                for (char c : fakeMac) if (c != ':') cleanMac += (wchar_t)c;
                RegSetValueExW(hSub, L"NetworkAddress", 0, REG_SZ,
                    (const BYTE*)cleanMac.c_str(),
                    (DWORD)((cleanMac.size() + 1) * sizeof(wchar_t)));
            }
            RegCloseKey(hSub);
        }
    }
    RegCloseKey(hBase);
}

// ─── BIOS ─────────────────────────────────────────────────────────────
void SpoofBiosUUID() {
    std::string fakeGUID = GenerateFakeGUID();
    std::wstring wFakeGUID(fakeGUID.begin(), fakeGUID.end());
    SpoofRegistryValue(HKEY_LOCAL_MACHINE,
        L"HARDWARE\\DESCRIPTION\\System\\BIOS",
        L"SystemIdentifier", wFakeGUID);
}

// ─── GPU ──────────────────────────────────────────────────────────────
void SpoofGpuUUID() {
    const wchar_t* nvidiaPath = L"SYSTEM\\CurrentControlSet\\Control\\Video";
    HKEY hBase;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, nvidiaPath, 0, KEY_READ, &hBase) != ERROR_SUCCESS) return;
    std::string fakeGUID = GenerateFakeGUID();
    std::wstring wFakeGUID(fakeGUID.begin(), fakeGUID.end());
    wchar_t subkey[256];
    DWORD idx = 0;
    while (RegEnumKeyW(hBase, idx++, subkey, 256) == ERROR_SUCCESS) {
        std::wstring fullPath = std::wstring(nvidiaPath) + L"\\" + subkey;
        SpoofRegistryValue(HKEY_LOCAL_MACHINE, fullPath.c_str(), L"VideoID", wFakeGUID);
    }
    RegCloseKey(hBase);
}

// ─── Steam ────────────────────────────────────────────────────────────
void SpoofSteamConfig() {
    wchar_t steamPath[MAX_PATH] = {};
    HKEY hSteam;
    DWORD sz = sizeof(steamPath);
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\WOW6432Node\\Valve\\Steam",
                      0, KEY_READ, &hSteam) == ERROR_SUCCESS) {
        RegQueryValueExW(hSteam, L"InstallPath", nullptr, nullptr, (BYTE*)steamPath, &sz);
        RegCloseKey(hSteam);
    }
    if (wcslen(steamPath) == 0) { std::wcout << L"[!] Steam not found\n"; return; }
    std::wstring configPath = std::wstring(steamPath) + L"\\config\\config.vdf";
    FILE* f;
    if (_wfopen_s(&f, configPath.c_str(), L"r+") != 0) {
        std::wcout << L"[!] Cannot open config.vdf\n"; return;
    }
    fseek(f, 0, SEEK_END);
    long sz2 = ftell(f); fseek(f, 0, SEEK_SET);
    std::string content(sz2, '\0');
    fread(content.data(), 1, sz2, f);
    std::string marker = "\"machineID\"";
    size_t pos = content.find(marker);
    if (pos != std::string::npos) {
        size_t valStart = content.find('"', pos + marker.size()) + 1;
        size_t valEnd   = content.find('"', valStart);
        std::string fakeMachineID = GenerateRandomHex(16);
        content.replace(valStart, valEnd - valStart, fakeMachineID);
        fseek(f, 0, SEEK_SET);
        fwrite(content.data(), 1, content.size(), f);
        std::cout << "[+] Steam machineID: " << fakeMachineID << "\n";
    }
    fclose(f);
}

// ─── Kernel Serials ───────────────────────────────────────────────────
bool SendSerialToDriver(DWORD ioctlCode, const std::wstring& serial) {
    HANDLE hDev = CreateFileW(L"\\\\.\\HWIDSpoof",
        GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hDev == INVALID_HANDLE_VALUE) {
        std::cout << "[-] Driver handle failed. Driver loaded?\n";
        return false;
    }
    SET_SERIAL_REQ req = {};
    wcsncpy_s(req.Serial, serial.c_str(), 63);
    DWORD bytesReturned = 0;
    BOOL ok = DeviceIoControl(hDev, ioctlCode, &req, sizeof(req),
                               nullptr, 0, &bytesReturned, nullptr);
    CloseHandle(hDev);
    return ok == TRUE;
}

void SpoofKernelSerials() {
    std::string diskSerial = GenerateFakeSerial();
    std::string volSerial  = GenerateRandomHex(8);
    std::wstring wDisk(diskSerial.begin(), diskSerial.end());
    std::wstring wVol(volSerial.begin(),   volSerial.end());
    std::cout << "[~] Disk Serial -> kernel: " << diskSerial << "\n";
    std::cout << (SendSerialToDriver(IOCTL_SET_DISK_SERIAL, wDisk) ? "[+] Done\n" : "[-] Failed\n");
    std::cout << "[~] Volume Serial -> kernel: " << volSerial << "\n";
    std::cout << (SendSerialToDriver(IOCTL_SET_VOLUME_SERIAL, wVol) ? "[+] Done\n" : "[-] Failed\n");
}

// ─── Main ─────────────────────────────────────────────────────────────
int main() {
    BOOL elevated = FALSE;
    HANDLE token;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION elev; DWORD sz = sizeof(elev);
        GetTokenInformation(token, TokenElevation, &elev, sz, &sz);
        elevated = elev.TokenIsElevated;
        CloseHandle(token);
    }
    if (!elevated) { std::cout << "[-] Run as Administrator!\n"; return 1; }

    std::cout << "=== HWID Spoofer - Rob Run (Steam) ===\n\n";
    std::cout << "[~] Spoofing MAC...\n";        SpoofMacAddress(GenerateFakeMac());   std::cout << "[+] Done\n";
    std::cout << "[~] Spoofing BIOS UUID...\n";  SpoofBiosUUID();                      std::cout << "[+] Done\n";
    std::cout << "[~] Spoofing GPU UUID...\n";   SpoofGpuUUID();                       std::cout << "[+] Done\n";
    std::cout << "[~] Spoofing Steam...\n";      SpoofSteamConfig();
    std::cout << "[~] Spoofing Kernel Serials...\n"; SpoofKernelSerials();

    std::cout << "\n[+] All done. Restart Steam then launch Rob Run.\n";
    system("pause");
    return 0;
}

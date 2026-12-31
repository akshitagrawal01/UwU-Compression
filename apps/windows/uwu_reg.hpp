#pragma once
// Every registry value the .uwu integration needs, in one list. The setup program writes and removes it with
// an undo log; DllRegisterServer in uwu_wic.dll uses the same list for a manual regsvr32.
// Keys are relative to HKEY_CURRENT_USER (one user) or HKEY_LOCAL_MACHINE (all users).
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "uwu_version.h"

namespace uwu {

struct RegValue {
    std::wstring key, name;
    DWORD type = REG_SZ;
    std::vector<uint8_t> data;
};

class RegList {
public:
    std::vector<RegValue> v;
    void sz(const std::wstring& key, const wchar_t* name, const std::wstring& s) {
        auto* b = reinterpret_cast<const uint8_t*>(s.c_str());
        v.push_back({key, name, REG_SZ, {b, b + (s.size() + 1) * sizeof(wchar_t)}});
    }
    void dw(const std::wstring& key, const wchar_t* name, DWORD d) {
        auto* b = reinterpret_cast<const uint8_t*>(&d);
        v.push_back({key, name, REG_DWORD, {b, b + 4}});
    }
    void bin(const std::wstring& key, const wchar_t* name, std::vector<uint8_t> d) { v.push_back({key, name, REG_BINARY, std::move(d)}); }
    void none(const std::wstring& key, const wchar_t* name) { v.push_back({key, name, REG_NONE, {}}); }
};

inline const std::wstring kCls = L"Software\\Classes\\";
inline const std::wstring kDecoderClsid = L"{F78FF5F0-05B6-44D5-8C3F-D6A7E24C50A7}";
inline const std::wstring kThumbClsid = L"{3E9A74E2-8C41-4F2A-9D1B-6A2C5E8F4B10}";
inline const std::wstring kWicDecoderInstance = L"CLSID\\{7ED96837-96F0-4812-B211-F13C24117ED3}\\Instance\\" + kDecoderClsid;
inline const std::wstring kThumbHandler = L"\\ShellEx\\{E357FCCD-A995-4576-B01F-234630154E96}";
inline const std::wstring kProgId = L"uwufile";
inline const std::wstring kAppKey = L"Software\\UwU-Compression";

// WIC decoder and Explorer thumbnails. Thumbnails run in the helper process of Windows (no DisableProcessIsolation): inside
// Explorer an old codec_native.dll would stay loaded after an update, and new files would get no thumbnails.
inline void reg_decoder(RegList& r, const std::wstring& dll) {
    const std::wstring k = kCls + L"CLSID\\" + kDecoderClsid;
    r.sz(k, L"", L"UwU Image Decoder");
    r.sz(k, L"Author", L"UwU-Compression contributors");
    r.sz(k, L"Description", L"WIC decoder for .uwu images");
    r.sz(k, L"FriendlyName", L"UwU Image Decoder");
    r.sz(k, L"Version", UWU_VERSION_W L".0");
    r.sz(k, L"SpecVersion", UWU_VERSION_W L".0");
    r.sz(k, L"Vendor", L"{ABA5021B-3C90-4A97-8321-FC4FA4131516}");
    r.sz(k, L"ContainerFormat", L"{B4D0FA47-ADFB-4BCF-A461-0151828ADB3D}");
    r.sz(k, L"MimeTypes", L"image/x-uwu");
    r.sz(k, L"FileExtensions", L".uwu");
    r.dw(k, L"ArbitrationPriority", 10);
    r.dw(k, L"SupportsAnimation", 0);
    r.dw(k, L"SupportsChromaKey", 0);
    r.dw(k, L"SupportsLossless", 1);
    r.dw(k, L"SupportsMultiframe", 0);
    r.sz(k + L"\\InprocServer32", L"", dll);
    r.sz(k + L"\\InprocServer32", L"ThreadingModel", L"Both");
    r.sz(k + L"\\Formats\\{6FDDC324-4E03-4BFE-B185-3D77768DC90C}", L"", L"");  // 24bppBGR
    r.sz(k + L"\\Formats\\{6FDDC324-4E03-4BFE-B185-3D77768DC90F}", L"", L"");  // 32bppBGRA
    const std::wstring p = k + L"\\Patterns\\0";
    r.dw(p, L"Position", 0);
    r.dw(p, L"Length", 4);
    r.bin(p, L"Pattern", {'U', 'W', 'U', '1'});
    r.bin(p, L"Mask", {0xFF, 0xFF, 0xFF, 0xFF});
    r.dw(p, L"EndOfStream", 0);
    r.sz(kCls + kWicDecoderInstance, L"CLSID", kDecoderClsid);
    r.sz(kCls + kWicDecoderInstance, L"FriendlyName", L"UwU Image Decoder");

    const std::wstring t = kCls + L"CLSID\\" + kThumbClsid;
    r.sz(t, L"", L"UwU Thumbnail Provider");
    r.sz(t + L"\\InprocServer32", L"", dll);
    r.sz(t + L"\\InprocServer32", L"ThreadingModel", L"Both");
    r.sz(kCls + L".uwu" + kThumbHandler, L"", kThumbClsid);
    r.sz(kCls + L"SystemFileAssociations\\.uwu" + kThumbHandler, L"", kThumbClsid);
}

// File type and viewer. `makeDefault` also makes .uwu open with the viewer (unless the user chose another app).
inline void reg_file_type(RegList& r, const std::wstring& dir, bool makeDefault) {
    const std::wstring view = dir + L"\\uwu_view.exe", ext = kCls + L".uwu", id = kCls + kProgId;
    r.sz(ext, L"Content Type", L"image/x-uwu");
    r.sz(ext, L"PerceivedType", L"image");
    r.none(ext + L"\\OpenWithProgids", kProgId.c_str());
    if (makeDefault) r.sz(ext, L"", kProgId);
    r.sz(kCls + L"SystemFileAssociations\\.uwu", L"PerceivedType", L"image");

    r.sz(id, L"", L"UwU image");
    r.sz(id, L"FriendlyTypeName", L"UwU image");
    r.sz(id + L"\\DefaultIcon", L"", L"\"" + view + L"\",0");
    r.sz(id + L"\\shell", L"", L"open");
    r.sz(id + L"\\shell\\open", L"FriendlyAppName", L"UwU Viewer");
    r.sz(id + L"\\shell\\open\\command", L"", L"\"" + view + L"\" \"%1\"");

    const std::wstring app = kCls + L"Applications\\uwu_view.exe";
    r.sz(app, L"FriendlyAppName", L"UwU Viewer");
    r.sz(app + L"\\SupportedTypes", L".uwu", L"");
    r.sz(app + L"\\shell\\open\\command", L"", L"\"" + view + L"\" \"%1\"");

    // Lists the viewer under Settings > Apps > Default apps.
    const std::wstring cap = kAppKey + L"\\Capabilities";
    r.sz(cap, L"ApplicationName", L"UwU Viewer");
    r.sz(cap, L"ApplicationDescription", L"Shows and converts .uwu images");
    r.sz(cap, L"ApplicationIcon", L"\"" + view + L"\",0");
    r.sz(cap + L"\\FileAssociations", L".uwu", kProgId);
    r.sz(L"Software\\RegisteredApplications", L"UwU-Compression", cap);
}

// Right-click menu "UwU" on common image files and on .uwu files.
inline void reg_context_menu(RegList& r, const std::wstring& dir) {
    const std::wstring conv = dir + L"\\uwu_converter.exe";
    auto menu = [&](const wchar_t* ext) {
        const std::wstring k = kCls + L"SystemFileAssociations\\" + ext + L"\\shell\\UwU";
        r.sz(k, L"MUIVerb", L"UwU");
        r.sz(k, L"Icon", L"\"" + conv + L"\",0");
        r.sz(k, L"SubCommands", L"");
        r.sz(k, L"MultiSelectModel", L"Player");  // without this Windows hides the entry above 15 files
        return k;
    };
    auto item = [&](const std::wstring& k, const wchar_t* id, const wchar_t* text, const wchar_t* verb) {
        const std::wstring s = k + L"\\shell\\" + id;
        r.sz(s, L"MUIVerb", text);
        r.sz(s, L"MultiSelectModel", L"Player");
        r.sz(s + L"\\command", L"", L"\"" + conv + L"\" --verb " + verb + L" \"%1\"");
    };
    for (const wchar_t* e : {L".png", L".jpg", L".jpeg", L".bmp", L".tga", L".ppm"}) {
        const std::wstring k = menu(e);
        const bool jpg = e[1] == L'j';
        item(k, L"1lossless", jpg ? L"Convert to .uwu (exact copy of the JPEG)" : L"Convert to .uwu (lossless)", L"lossless");
        item(k, L"2lossy", L"Convert to .uwu (smaller, lossy)", L"lossy");
        item(k, L"3open", L"Open in UwU Converter...", L"open");
    }
    const std::wstring k = menu(L".uwu");
    item(k, L"1back", L"Convert back (original JPEG, or PNG)", L"auto");
    item(k, L"2png", L"Convert to PNG", L"png");
    item(k, L"3jpg", L"Convert to JPG", L"jpg");
    item(k, L"4open", L"Open in UwU Converter...", L"open");
}

inline LSTATUS reg_write(HKEY root, const RegValue& x) {
    HKEY k = nullptr;
    LSTATUS e = RegCreateKeyExW(root, x.key.c_str(), 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
    if (e) return e;
    e = RegSetValueExW(k, x.name.c_str(), 0, x.type, x.data.data(), DWORD(x.data.size()));
    RegCloseKey(k);
    return e;
}

inline bool reg_read(HKEY root, const std::wstring& key, const std::wstring& name, DWORD& type, std::vector<uint8_t>& data) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k)) return false;
    DWORD n = 0;
    LSTATUS e = RegQueryValueExW(k, name.c_str(), nullptr, &type, nullptr, &n);
    if (!e) {
        data.resize(n);
        e = RegQueryValueExW(k, name.c_str(), nullptr, &type, data.data(), &n);
        data.resize(n);
    }
    RegCloseKey(k);
    return e == ERROR_SUCCESS;
}

inline std::wstring reg_string(HKEY root, const std::wstring& key, const std::wstring& name) {
    DWORD t = 0;
    std::vector<uint8_t> d;
    if (!reg_read(root, key, name, t, d) || (t != REG_SZ && t != REG_EXPAND_SZ)) return L"";
    std::wstring s(reinterpret_cast<const wchar_t*>(d.data()), d.size() / 2);
    while (!s.empty() && !s.back()) s.pop_back();
    return s;
}

inline void reg_delete_value(HKEY root, const std::wstring& key, const std::wstring& name) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k)) return;
    RegDeleteValueW(k, name.c_str());
    RegCloseKey(k);
}

inline bool reg_key_exists(HKEY root, const std::wstring& key) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k)) return false;
    RegCloseKey(k);
    return true;
}

inline bool reg_key_empty(HKEY root, const std::wstring& key) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k)) return false;
    DWORD subs = 1, vals = 1;
    LSTATUS e = RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, &subs, nullptr, nullptr, &vals, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(k);
    return !e && !subs && !vals;
}

} // namespace uwu

#pragma once
#include <iterator>
#include <cstring>
#include <algorithm>
#include "waydisplay/wd_config.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "waydisplay/wd_protocol.h"
#include "dialog.h"
extern "C" {
#include "wd_security_identity.h"
}

namespace waydisplay {

enum class Mode { Off, Lite, Full };

enum class AudioMode : uint8_t { Auto, On, None };

inline constexpr uint32_t codecs[] = {WD_VIDEO_CODEC_MASK, WD_VIDEO_CODEC_H264, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_AV1};

// Only the fixed, versioned fields in Profile are persisted under HKCU.
struct Profile {
    uint32_t version = 1, link = 0;
    uint16_t fps = WD_CLIENT_DEFAULT_SESSION_FPS;
    uint8_t clipboard = 0;
    AudioMode audio = AudioMode::Auto;
    char address[32]{};
    uint16_t tcp = WD_DEFAULT_TCP_PORT, udp = WD_CLIENT_DEFAULT_UDP_PORT;
    Mode mode = Mode::Off;
    uint8_t tileTransport = WD_TILE_AUTO;
    uint8_t videoMode = WD_VIDEO_MODE_AUTO;
    uint32_t videoCodec = WD_VIDEO_CODEC_MASK;
    uint8_t fullscreen = 0;
    uint8_t logging = 0;
    char fingerprint[WD_SECURITY_PIN_TEXT_BYTES + 1]{};
    bool valid() const {
        return version == 1 && fps && fps <= WD_MAX_SESSION_FPS && tcp && udp &&
            mode >= Mode::Off && mode <= Mode::Full && audio <= AudioMode::None &&
            (tileTransport == WD_TILE_AUTO || tileTransport == WD_TILE_UDP || tileTransport == WD_TILE_TCP) &&
            videoMode <= WD_VIDEO_MODE_FORCE && std::find(std::begin(codecs), std::end(codecs), videoCodec) != std::end(codecs) &&
            !address[sizeof(address) - 1] && !fingerprint[sizeof(fingerprint) - 1] && logging <= 1 && fullscreen <= 1 && clipboard <= 1;
    }
};

struct Settings : Profile {
    wd_security_pin pin{};
    unsigned char password[WD_SECURITY_PASSWORD_MAX_BYTES + 1]{};
    size_t length = 0;
    void clear() {
        SecureZeroMemory(password, sizeof(password));
        length = 0;
    }
    ~Settings() { clear(); }
};

// Shared resource handles stay valid for every connection attempt.
inline void setWindowIcons(HWND window) {
    auto apply = [window](WPARAM kind, int width, int height) {
        HANDLE icon = LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(ID_APP_ICON), IMAGE_ICON,
                                 GetSystemMetrics(width), GetSystemMetrics(height), LR_SHARED);
        if (icon) SendMessageW(window, WM_SETICON, kind, reinterpret_cast<LPARAM>(icon));
    };
    apply(ICON_SMALL, SM_CXSMICON, SM_CYSMICON);
    apply(ICON_BIG, SM_CXICON, SM_CYICON);
}

inline void showPolicy(HWND window, Mode mode) {
    EnableWindow(GetDlgItem(window, ID_PASSWORD), mode != Mode::Off);
    EnableWindow(GetDlgItem(window, ID_PIN), mode == Mode::Full);
    SetDlgItemTextW(window, ID_NOTICE, mode == Mode::Full ?
        L"Verify the fingerprint with the server owner before connecting. Full mode authenticates and encrypts the session." :
        mode == Mode::Lite ? L"Lite verifies a password. Screen and input traffic remain readable and modifiable. Use a trusted network or VPN." :
        L"No authentication or encryption. Use only on a trusted network or VPN.");
}

inline constexpr wchar_t profileKey[] = L"Software\\WayDisplay\\Profiles";

inline void listProfiles(HWND w, const wchar_t* current = L"") {
    SendDlgItemMessageW(w, ID_PROFILE, CB_RESETCONTENT, 0, 0);
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, profileKey, 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        for (DWORD i = 0; ; ++i) {
            wchar_t name[65]{};
            DWORD len = DWORD(std::size(name)), type = 0;
            auto rc = RegEnumValueW(key, i, name, &len, nullptr, &type, nullptr, nullptr);
            if (rc == ERROR_MORE_DATA) continue;
            if (rc != ERROR_SUCCESS) break;
            if (len && type == REG_BINARY)
                SendDlgItemMessageW(w, ID_PROFILE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name));
        }
        RegCloseKey(key);
    }
    SetDlgItemTextW(w, ID_PROFILE, current);
}

inline void displayProfile(HWND w, const Profile& p) {
    SetDlgItemTextA(w, ID_ADDRESS, p.address);
    SetDlgItemInt(w, ID_TCP, p.tcp, FALSE);
    SetDlgItemInt(w, ID_UDP, p.udp, FALSE);
    SetDlgItemInt(w, ID_FPS, p.fps, FALSE);
    SetDlgItemInt(w, ID_LINK, p.link, FALSE);
    SetDlgItemTextA(w, ID_PIN, p.fingerprint);
    SetDlgItemTextW(w, ID_PASSWORD, L"");
    CheckDlgButton(w, ID_FULLSCREEN, p.fullscreen);
    CheckDlgButton(w, ID_LOG, p.logging);
    CheckDlgButton(w, ID_CLIPBOARD, p.clipboard);
    SendDlgItemMessageW(w, ID_AUDIO, CB_SETCURSEL, int(p.audio), 0);
    SendDlgItemMessageW(w, ID_MODE, CB_SETCURSEL, int(p.mode), 0);
    SendDlgItemMessageW(w, ID_TRANSPORT, CB_SETCURSEL,
                        p.tileTransport == WD_TILE_AUTO ? 0 : p.tileTransport == WD_TILE_UDP ? 1 : 2, 0);
    EnableWindow(GetDlgItem(w, ID_UDP), p.tileTransport != WD_TILE_TCP);
    SendDlgItemMessageW(w, ID_VIDEO_MODE, CB_SETCURSEL, p.videoMode, 0);
    for (size_t i = 0; i < std::size(codecs); ++i)
        if (codecs[i] == p.videoCodec) SendDlgItemMessageW(w, ID_VIDEO_CODEC, CB_SETCURSEL, i, 0);
    EnableWindow(GetDlgItem(w, ID_VIDEO_CODEC), p.videoMode != WD_VIDEO_MODE_OFF);
    showPolicy(w, p.mode);
}

inline INT_PTR CALLBACK launcher(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto* settings = reinterpret_cast<Settings*>(GetWindowLongPtrW(window, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        setWindowIcons(window);
        SetWindowLongPtrW(window, DWLP_USER, lp);
        settings = reinterpret_cast<Settings*>(lp);
        for (auto label : {L"Off", L"Lite (password only)", L"Full (encrypted)"})
            SendDlgItemMessageW(window, ID_MODE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        for (auto label : {L"Auto (prefer UDP)", L"UDP only", L"TCP only"})
            SendDlgItemMessageW(window, ID_TRANSPORT, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        for (auto label : {L"Auto", L"Disabled (tiles only)", L"Force video"})
            SendDlgItemMessageW(window, ID_VIDEO_MODE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        for (auto label : {L"Auto", L"H.264", L"H.265 (HEVC)", L"AV1"})
            SendDlgItemMessageW(window, ID_VIDEO_CODEC, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        for (auto label : {L"Auto", L"On", L"None"})
            SendDlgItemMessageW(window, ID_AUDIO, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        SendDlgItemMessageW(window, ID_PROFILE, CB_LIMITTEXT, 64, 0);
        listProfiles(window);
        displayProfile(window, *settings);
        return TRUE;
    }
    if (msg != WM_COMMAND || !settings) return FALSE;
    auto& s = *settings;
    if (LOWORD(wp) == IDCANCEL) {
        EndDialog(window, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wp) == ID_TRANSPORT && HIWORD(wp) == CBN_SELCHANGE) {
        const auto index = SendDlgItemMessageW(window, ID_TRANSPORT, CB_GETCURSEL, 0, 0);
        s.tileTransport = index == 0 ? WD_TILE_AUTO : index == 1 ? WD_TILE_UDP : WD_TILE_TCP;
        EnableWindow(GetDlgItem(window, ID_UDP), s.tileTransport != WD_TILE_TCP);
        return TRUE;
    }
    if (LOWORD(wp) == ID_VIDEO_MODE && HIWORD(wp) == CBN_SELCHANGE) {
        s.videoMode = uint8_t(SendDlgItemMessageW(window, ID_VIDEO_MODE, CB_GETCURSEL, 0, 0));
        EnableWindow(GetDlgItem(window, ID_VIDEO_CODEC), s.videoMode != WD_VIDEO_MODE_OFF);
        return TRUE;
    }
    if (LOWORD(wp) == ID_MODE && HIWORD(wp) == CBN_SELCHANGE) {
        s.mode = Mode(SendDlgItemMessageW(window, ID_MODE, CB_GETCURSEL, 0, 0));
        showPolicy(window, s.mode);
        return TRUE;
    }
    const auto action = LOWORD(wp);
    wchar_t name[65]{};
    if (action == ID_PROFILE && HIWORD(wp) == CBN_SELCHANGE) {
        auto index = SendDlgItemMessageW(window, ID_PROFILE, CB_GETCURSEL, 0, 0);
        if (index == CB_ERR) return TRUE;
        SendDlgItemMessageW(window, ID_PROFILE, CB_GETLBTEXT, index, reinterpret_cast<LPARAM>(name));
        Profile profile{};
        DWORD bytes = sizeof(profile);
        if (RegGetValueW(HKEY_CURRENT_USER, profileKey, name, RRF_RT_REG_BINARY, nullptr, &profile, &bytes) ||
            bytes != sizeof(profile) || !profile.valid()) {
            MessageBoxW(window, L"Cannot read this profile.", L"WayDisplay", MB_ICONWARNING);
        } else {
            s.clear();
            static_cast<Profile&>(s) = profile;
            displayProfile(window, profile);
        }
        return TRUE;
    }
    if (action != IDOK && action != ID_SAVE && action != ID_DELETE) return FALSE;
    if (s.mode != Mode::Off && s.mode != Mode::Lite && s.mode != Mode::Full) return TRUE;
    auto invalid = [&](int id, const wchar_t* text) {
        MessageBoxW(window, text, L"WayDisplay", MB_ICONWARNING);
        SetFocus(GetDlgItem(window, id));
        return TRUE;
    };
    if (action != IDOK && !GetDlgItemTextW(window, ID_PROFILE, name, int(std::size(name))))
        return invalid(ID_PROFILE, L"Enter a profile name.");
    if (action == ID_DELETE) {
        if (MessageBoxW(window, L"Delete this saved profile?", name, MB_YESNO | MB_DEFBUTTON2) == IDYES) {
            if (RegDeleteKeyValueW(HKEY_CURRENT_USER, profileKey, name))
                return invalid(ID_PROFILE, L"Could not delete profile.");
            listProfiles(window);
        }
        return TRUE;
    }
    BOOL ok;
    s.link = GetDlgItemInt(window, ID_LINK, &ok, FALSE);
    if (!ok) return invalid(ID_LINK, L"Enter a link limit in KiB/s or 0 for automatic.");
    UINT fps = GetDlgItemInt(window, ID_FPS, &ok, FALSE);
    if (!ok || !fps || fps > WD_MAX_SESSION_FPS) return invalid(ID_FPS, L"Enter 1 to 240 FPS.");
    s.fps = uint16_t(fps);
    s.audio = AudioMode(SendDlgItemMessageW(window, ID_AUDIO, CB_GETCURSEL, 0, 0));
    s.clipboard = IsDlgButtonChecked(window, ID_CLIPBOARD) == BST_CHECKED;
    in_addr ip{};
    GetDlgItemTextA(window, ID_ADDRESS, s.address, sizeof(s.address));
    if (GetWindowTextLengthW(GetDlgItem(window, ID_ADDRESS)) > 15 || inet_pton(AF_INET, s.address, &ip) != 1)
        return invalid(ID_ADDRESS, L"Enter the server IPv4 address.");
    UINT tcp = GetDlgItemInt(window, ID_TCP, nullptr, FALSE), udp = GetDlgItemInt(window, ID_UDP, nullptr, FALSE);
    if (!tcp || tcp > 65535) return invalid(ID_TCP, L"Enter a TCP port from 1 to 65535.");
    if (s.tileTransport == WD_TILE_TCP) udp = s.udp;
    if (!udp || udp > 65535) return invalid(ID_UDP, L"Enter a UDP port from 1 to 65535.");
    s.tcp = uint16_t(tcp);
    s.udp = uint16_t(udp);
    const auto codec = size_t(SendDlgItemMessageW(window, ID_VIDEO_CODEC, CB_GETCURSEL, 0, 0));
    if (codec >= std::size(codecs) || s.videoMode > WD_VIDEO_MODE_FORCE) return TRUE;
    s.videoCodec = codecs[codec];
    s.fullscreen = IsDlgButtonChecked(window, ID_FULLSCREEN) == BST_CHECKED;
    s.logging = IsDlgButtonChecked(window, ID_LOG) == BST_CHECKED;
    GetDlgItemTextA(window, ID_PIN, s.fingerprint, sizeof(s.fingerprint));
    if (s.mode == Mode::Full && wd_security_pin_parse(s.fingerprint, &s.pin))
        return invalid(ID_PIN, L"Paste the complete mldsa65-sha384: fingerprint from waydisplay-security fingerprint.");
    if (action == ID_SAVE) {
        const auto& profile = static_cast<const Profile&>(s);
        if (!profile.valid() || RegSetKeyValueW(HKEY_CURRENT_USER, profileKey, name, REG_BINARY, &profile, sizeof(profile)))
            return invalid(ID_PROFILE, L"Could not save profile.");
        listProfiles(window, name);
        return TRUE;
    }
    if (s.mode != Mode::Off) {
        wchar_t password[WD_SECURITY_PASSWORD_MAX_BYTES + 2]{};
        int count = GetDlgItemTextW(window, ID_PASSWORD, password, int(std::size(password)));
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, password, count,
                                       reinterpret_cast<char*>(s.password), sizeof(s.password), nullptr, nullptr);
        SecureZeroMemory(password, sizeof(password));
        if (bytes <= 0 || bytes > WD_SECURITY_PASSWORD_MAX_BYTES) {
            s.clear();
            return invalid(ID_PASSWORD, L"Enter a password of 1 to 1024 UTF-8 bytes.");
        }
        s.length = size_t(bytes);
    }
    SetDlgItemTextW(window, ID_PASSWORD, L"");
    EndDialog(window, IDOK);
    return TRUE;
}
} // namespace waydisplay

#pragma once
#include <iterator>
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

struct Settings {
    char address[32]{};
    uint16_t tcp = WD_DEFAULT_TCP_PORT, udp = WD_CLIENT_DEFAULT_UDP_PORT;
    Mode mode = Mode::Off;
    uint8_t tileTransport = WD_TILE_AUTO;
    uint8_t videoMode = WD_VIDEO_MODE_AUTO;
    uint32_t videoCodec = WD_VIDEO_CODEC_MASK;
    bool fullscreen = false;
    bool logging = false;
    char fingerprint[WD_SECURITY_PIN_TEXT_BYTES + 1]{};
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

inline INT_PTR CALLBACK launcher(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto* settings = reinterpret_cast<Settings*>(GetWindowLongPtrW(window, DWLP_USER));
    static constexpr uint32_t codecs[] = {WD_VIDEO_CODEC_MASK, WD_VIDEO_CODEC_H264, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_AV1};
    if (msg == WM_INITDIALOG) {
        setWindowIcons(window);
        SetWindowLongPtrW(window, DWLP_USER, lp);
        settings = reinterpret_cast<Settings*>(lp);
        SetDlgItemTextA(window, ID_ADDRESS, settings->address);
        SetDlgItemInt(window, ID_TCP, settings->tcp, FALSE);
        SetDlgItemInt(window, ID_UDP, settings->udp, FALSE);
        SetDlgItemTextA(window, ID_PIN, settings->fingerprint);
        CheckDlgButton(window, ID_FULLSCREEN, settings->fullscreen ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, ID_LOG, settings->logging ? BST_CHECKED : BST_UNCHECKED);
        for (auto label : {L"Off", L"Lite (password only)", L"Full (encrypted)"})
            SendDlgItemMessageW(window, ID_MODE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        SendDlgItemMessageW(window, ID_MODE, CB_SETCURSEL, int(settings->mode), 0);
        for (auto label : {L"Auto (prefer UDP)", L"UDP only", L"TCP only"})
            SendDlgItemMessageW(window, ID_TRANSPORT, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        SendDlgItemMessageW(window, ID_TRANSPORT, CB_SETCURSEL,
                            settings->tileTransport == WD_TILE_AUTO ? 0 : settings->tileTransport == WD_TILE_UDP ? 1 : 2, 0);
        EnableWindow(GetDlgItem(window, ID_UDP), settings->tileTransport != WD_TILE_TCP);
        for (auto label : {L"Auto", L"Disabled (tiles only)", L"Force video"})
            SendDlgItemMessageW(window, ID_VIDEO_MODE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        SendDlgItemMessageW(window, ID_VIDEO_MODE, CB_SETCURSEL, settings->videoMode, 0);
        for (auto label : {L"Auto", L"H.264", L"H.265 (HEVC)", L"AV1"})
            SendDlgItemMessageW(window, ID_VIDEO_CODEC, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        for (size_t i = 0; i < std::size(codecs); ++i)
            if (codecs[i] == settings->videoCodec) SendDlgItemMessageW(window, ID_VIDEO_CODEC, CB_SETCURSEL, i, 0);
        EnableWindow(GetDlgItem(window, ID_VIDEO_CODEC), settings->videoMode != WD_VIDEO_MODE_OFF);
        showPolicy(window, settings->mode);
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
    if (LOWORD(wp) != IDOK) return FALSE;
    if (s.mode != Mode::Off && s.mode != Mode::Lite && s.mode != Mode::Full) return TRUE;
    auto invalid = [&](int id, const wchar_t* text) {
        MessageBoxW(window, text, L"WayDisplay", MB_ICONWARNING);
        SetFocus(GetDlgItem(window, id));
        return TRUE;
    };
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

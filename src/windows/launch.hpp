#pragma once
#include "transport.hpp"

namespace waydisplay {

// Modeless so editing a command leaves the network, audio and viewer running.
class RemoteLaunch {
    HWND dialog = nullptr;
    wd_launch_command_payload request{};
    bool ready = false;

    static INT_PTR CALLBACK procedure(HWND w, UINT message, WPARAM wp, LPARAM lp) {
        if (message == WM_INITDIALOG) {
            SetWindowLongPtrW(w, DWLP_USER, lp);
            setWindowIcons(w);
            return TRUE;
        }
        auto* self = reinterpret_cast<RemoteLaunch*>(GetWindowLongPtrW(w, DWLP_USER));
        if (!self) return FALSE;
        if (message == WM_DESTROY) self->dialog = nullptr;
        if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wp) == IDCANCEL)) {
            DestroyWindow(w);
            return TRUE;
        }
        if (message != WM_COMMAND || LOWORD(wp) != IDOK) return FALSE;
        wchar_t text[WD_LAUNCH_COMMAND_MAX_BYTES]{};
        GetDlgItemTextW(w, ID_COMMAND, text, int(std::size(text)));
        auto& request = self->request;
        std::memset(request.command, 0, sizeof(request.command));
        if (GetWindowTextLengthW(GetDlgItem(w, ID_COMMAND)) >= int(std::size(text)) ||
            !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, request.command, sizeof(request.command),
                                 nullptr, nullptr) || !wd_launch_command_payload_valid(&request)) {
            MessageBoxW(w, L"Use a single command of up to 255 UTF-8 bytes, or leave it empty for the default.",
                        L"WayDisplay", MB_ICONWARNING);
            return TRUE;
        }
        self->ready = true;
        DestroyWindow(w);
        return TRUE;
    }

  public:
    ~RemoteLaunch() { if (dialog) DestroyWindow(dialog); }
    void show(HWND owner, const wd_server_config_payload& c) {
        if (!dialog) {
            request = {c.session_id, c.connection_token, {}};
            dialog = CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(ID_LAUNCH), owner,
                                        procedure, reinterpret_cast<LPARAM>(this));
            require(dialog != nullptr, "Cannot open application launcher");
        }
        ShowWindow(dialog, SW_SHOW);
        SetForegroundWindow(dialog);
        SetFocus(GetDlgItem(dialog, ID_COMMAND));
    }

    void update(Socket& control) {
        MSG msg;
        while (dialog && PeekMessageW(&msg, dialog, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                PostQuitMessage(int(msg.wParam));
                break;
            }
            if (!IsDialogMessageW(dialog, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (ready) {
            control.message(WD_MSG_LAUNCH_COMMAND, request);
            ready = false;
        }
    }
};
} // namespace waydisplay

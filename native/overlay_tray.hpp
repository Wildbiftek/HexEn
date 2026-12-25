#pragma once
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <filesystem>
#include <functional>
#include <stdexcept>

// Own a real, hidden top-level window so Explorer broadcasts TaskbarCreated
// after restarting. All shell interaction stays on the UI thread.
class HexEnTray {
public:
    enum Action { Panel = 1, Toggle, Mini, Previous, Next, Import, Exit, Reveal, Imported,
                  Compact, Retry, LockGame, Monitor, AutoCapture, WindowsCapture, Duplication, DiagReport, SwitchPlayer };
    std::function<std::wstring()> capture_summary;
    bool frame_gen_only=false;
    HexEnTray() = default;
    HexEnTray(const HexEnTray&) = delete;
    HexEnTray& operator=(const HexEnTray&) = delete;
    ~HexEnTray() { close(); }

    // Tray startup controls visibility and bypass. Every interactive player
    // still needs a route back when the user hides the panel.
    static bool interactive(bool tray_start, int run_seconds, int session_seconds, bool log_session) {
        return tray_start || (run_seconds==0 && !(log_session && session_seconds>0));
    }

    // False means a running instance has been asked to show its controls.
    bool claim() {
        lock_ = CreateMutexW(nullptr, FALSE, L"Local\\HexEn.Tray.v1");
        if (!lock_) throw std::runtime_error("Cannot open the HexEn tray mutex");
        if (GetLastError()!=ERROR_ALREADY_EXISTS) return true;
        for (int i=0; i<40; ++i) {
            if (HWND other = FindWindowW(window_class, nullptr)) {
                if (PostMessageW(other, reveal, 0, 0)) return false;
            }
            Sleep(50);
        }
        throw std::runtime_error("A HexEn tray instance is starting or closing. Try again shortly.");
    }

    void start(const std::atomic<bool>& enabled, std::function<void(Action)> send, bool setup = false) {
        setup_ = setup;
        enabled_ = &enabled;
        send_ = std::move(send);
        created_ = RegisterWindowMessageW(L"TaskbarCreated");
        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = dispatch;
        wc.lpszClassName = window_class;
        if (!RegisterClassW(&wc) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("Cannot register tray window");
        window_ = CreateWindowExW(WS_EX_TOOLWINDOW,window_class,L"HexEn",WS_POPUP,
                                  0,0,0,0,nullptr,nullptr,wc.hInstance,this);
        if (!window_) throw std::runtime_error("Cannot create tray window");
        icon_ = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
        if (!publish(NIM_ADD))
            throw std::runtime_error("Windows notification area unavailable. Run HexEn-Tray.cmd on the unlocked desktop.");
    }

    void refresh() {
        if (window_ && !publish(NIM_MODIFY)) retry();
    }

    // Warn from the Windows notification area when an Exclusive Fullscreen game hides the overlay.
    // Must be called on the UI thread (the thread that owns window_).
    void set_fse_warning(bool active, const std::wstring& app_name = {}, bool pop_balloon = false) {
        const bool changed = (fse_warning_ != active) || (active && !app_name.empty() && fse_app_ != app_name);
        fse_warning_ = active;
        if (active) {
            if (!app_name.empty()) fse_app_ = app_name;
        } else {
            fse_app_.clear();
        }
        if (!window_) return;
        if (active && pop_balloon) {
            NOTIFYICONDATAW info = data_;
            info.cbSize = sizeof(info);
            info.hWnd = window_;
            info.uID = 1;
            info.uFlags = NIF_INFO | NIF_TIP | NIF_SHOWTIP;
            info.dwInfoFlags = NIIF_WARNING | NIIF_NOSOUND;
            lstrcpynW(info.szTip, L"HexEn   |   Paused for Exclusive Fullscreen (use Borderless)", 128);
            lstrcpynW(info.szInfoTitle, L"HexEn — Paused for Exclusive Fullscreen", 64);
            std::wstring body = fse_app_.empty()
                ? L"Exclusive Fullscreen blocks external overlays. HexEn paused its UI and effect — switch the game to Borderless Windowed mode, then press Ctrl+Alt+F8 or Insert."
                : (fse_app_ + L" is in Exclusive Fullscreen, which clashes with external overlays. HexEn paused its UI and effect — switch to Borderless Windowed mode, then press Ctrl+Alt+F8 or Insert.");
            lstrcpynW(info.szInfo, body.c_str(), 256);
            Shell_NotifyIconW(NIM_MODIFY, &info);
        } else if (changed) {
            refresh();
        }
    }

    // The wizard owns its picker and progress console. Never pass a user
    // selected path through a command line or block the overlay's event loop.
    void import_weights(const std::filesystem::path& root) {
        if (import_) return;
        wchar_t system[MAX_PATH]{};
        UINT len = GetSystemDirectoryW(system, MAX_PATH);
        std::error_code ec;
        if (!len || len >= MAX_PATH || !std::filesystem::is_regular_file(root/L"Onboard-DLSS5.cmd",ec)) {
            MessageBoxW(window_,L"Keep HexEn with its Onboard-DLSS5.cmd and scripts folder.",
                        L"HexEn setup",MB_ICONERROR);
            return;
        }
        auto cmd = std::filesystem::path(system)/L"cmd.exe";
        wchar_t args[] = L"cmd.exe /d /c .\\Onboard-DLSS5.cmd --tray-import --no-launch";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(cmd.c_str(),args,nullptr,nullptr,FALSE,CREATE_NEW_CONSOLE,
                            nullptr,root.c_str(),&si,&pi)) {
            MessageBoxW(window_,L"Could not start the importer. Open Onboard-DLSS5.cmd in the HexEn folder.",
                        L"HexEn setup",MB_ICONERROR);
            return;
        }
        CloseHandle(pi.hThread);
        import_=pi.hProcess;
        SetTimer(window_,2,1000,nullptr);
        refresh();
    }

    void close() {
        if (window_) {
            KillTimer(window_,1);
            KillTimer(window_,2);
            Shell_NotifyIconW(NIM_DELETE,&data_);
            DestroyWindow(window_);
            window_ = nullptr;
        }
        if (icon_) DestroyIcon(icon_);
        icon_=nullptr;
        if (import_) CloseHandle(import_);
        import_=nullptr;
        if (lock_) CloseHandle(lock_);
        lock_ = nullptr;
    }

private:
    static constexpr const wchar_t* window_class = L"HexEn.TrayWindow.v1";
    static constexpr UINT notify = WM_APP+80, reveal = WM_APP+81;
    HANDLE lock_ = nullptr;
    HWND window_ = nullptr;
    HICON icon_ = nullptr;
    HANDLE import_ = nullptr;
    bool setup_ = false;
    bool fse_warning_ = false;
    std::wstring fse_app_;
    NOTIFYICONDATAW data_{};
    UINT created_ = 0;
    bool version4_ = false;
    int retries_ = 0;
    const std::atomic<bool>* enabled_ = nullptr;
    std::function<void(Action)> send_;
    bool publish(DWORD op) {
        const bool active = enabled_->load(std::memory_order_relaxed);
        data_.cbSize = sizeof(data_);
        data_.hWnd = window_;
        data_.uID = 1;
        data_.uFlags = NIF_ICON|NIF_MESSAGE|NIF_TIP|NIF_SHOWTIP;
        data_.uCallbackMessage = notify;
        data_.hIcon = icon_;
        if (!data_.hIcon) data_.hIcon = LoadIconW(nullptr,MAKEINTRESOURCEW(32512));
        lstrcpynW(data_.szTip,
                 fse_warning_ ? L"HexEn   |   Paused for Exclusive Fullscreen (use Borderless)" :
                 frame_gen_only ? (active ? L"HexEn   |   Frame generation" : L"HexEn   |   Frame generation paused") :
                 import_ ? L"HexEn   |   Import in progress" :
                 setup_ ? L"HexEn   |   Click to import weights" : active ? L"HexEn   |   Enabled" : L"HexEn   |   Paused",128);
        if (!Shell_NotifyIconW(op,&data_)) return false;
        if (op==NIM_ADD) {
            data_.uVersion = NOTIFYICON_VERSION_4;
            version4_ = Shell_NotifyIconW(NIM_SETVERSION,&data_) != FALSE;
        }
        KillTimer(window_,1);
        retries_ = 0;
        return true;
    }
    void retry() {
        if (++retries_<=10) SetTimer(window_,1,1000,nullptr);
        else {
            KillTimer(window_,1);
            send_(Reveal);
        }
    }
    void menu(POINT pt) {
        HMENU m = CreatePopupMenu();
        if (!m) return;
        if (fse_warning_) {
            std::wstring warn = fse_app_.empty()
                ? L"Paused for Exclusive Fullscreen — switch game to Borderless"
                : (L"Paused for Exclusive Fullscreen (" + fse_app_ + L") — switch to Borderless");
            AppendMenuW(m, MF_STRING | MF_GRAYED, 0, warn.c_str());
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        }
        if (frame_gen_only) {
            AppendMenuW(m,MF_STRING|MF_GRAYED,0,L"HexEn · Standalone frame generation");
            AppendMenuW(m,MF_STRING,Panel,L"Show or hide controls\tInsert");
            AppendMenuW(m,MF_STRING,Toggle,enabled_->load() ? L"Pause frame generation\tCtrl+Alt+F8" : L"Resume frame generation\tCtrl+Alt+F8");
        } else if (!setup_) {
            AppendMenuW(m,MF_STRING,Panel,L"Show or hide controls\tInsert");
            AppendMenuW(m,MF_STRING,Toggle,enabled_->load() ? L"Pause enhancement\tCtrl+Alt+F8" : L"Enable enhancement\tCtrl+Alt+F8");
            AppendMenuW(m,MF_STRING,Compact,L"Toggle compact controls");
            AppendMenuW(m,MF_STRING,Mini,L"Toggle status pill\tCtrl+Alt+N");
            if (capture_summary) {
                AppendMenuW(m,MF_SEPARATOR,0,nullptr);
                AppendMenuW(m,MF_STRING|MF_GRAYED,0,capture_summary().c_str());
                AppendMenuW(m,MF_STRING,Retry,L"Retry capture");
                AppendMenuW(m,MF_STRING,LockGame,L"Lock to foreground in 3 seconds");
                AppendMenuW(m,MF_STRING,Monitor,L"Use whole display");
                AppendMenuW(m,MF_STRING,AutoCapture,L"Capture automatically");
                AppendMenuW(m,MF_STRING,WindowsCapture,L"Use Windows Graphics Capture");
                AppendMenuW(m,MF_STRING,Duplication,L"Use Desktop Duplication (DXGI)");
            }
            AppendMenuW(m,MF_SEPARATOR,0,nullptr);
            AppendMenuW(m,MF_STRING,Previous,L"Previous preset");
            AppendMenuW(m,MF_STRING,Next,L"Next preset");
            AppendMenuW(m,MF_SEPARATOR,0,nullptr);
        }
        AppendMenuW(m,MF_STRING|(import_ ? MF_GRAYED : 0),SwitchPlayer,
                    frame_gen_only ? L"Return to enhancement tray..." : L"Frame generation only (primary display)");
        if (!frame_gen_only) AppendMenuW(m,MF_STRING|(import_ ? MF_GRAYED : 0),Import,
                    import_ ? L"Import in progress..." : L"Import weights...");
        if (!frame_gen_only) AppendMenuW(m,MF_STRING,DiagReport,L"Copy diagnostic report (GitHub/forums)");
        AppendMenuW(m,MF_SEPARATOR,0,nullptr);
        AppendMenuW(m,MF_STRING,Exit,L"Exit HexEn\tCtrl+Alt+F12");
        if (pt.x==-1 && pt.y==-1) GetCursorPos(&pt);
        SetForegroundWindow(window_);
        UINT id = TrackPopupMenuEx(m,TPM_RIGHTBUTTON|TPM_RETURNCMD|TPM_NONOTIFY,
                                   pt.x,pt.y,window_,nullptr);
        DestroyMenu(m);
        PostMessageW(window_,WM_NULL,0,0);
        if ((id>=Panel && id<=Exit) || (id>=Compact && id<=SwitchPlayer)) send_(static_cast<Action>(id));
        else Shell_NotifyIconW(NIM_SETFOCUS,&data_);
    }
    static LRESULT CALLBACK dispatch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg==WM_NCCREATE) {
            auto cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto s = reinterpret_cast<HexEnTray*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if (!s || !s->window_) return DefWindowProcW(hwnd,msg,wp,lp);
        if ((s->created_ && msg==s->created_) || (msg==WM_TIMER && wp==1)) {
            if (!s->publish(NIM_ADD) && !s->publish(NIM_MODIFY)) s->retry();
            return 0;
        }
        if (msg==WM_TIMER && wp==2) {
            if (s->import_ && WaitForSingleObject(s->import_,0)==WAIT_OBJECT_0) {
                DWORD code=1;
                GetExitCodeProcess(s->import_,&code);
                KillTimer(hwnd,2);
                CloseHandle(s->import_);
                s->import_=nullptr;
                s->refresh();
                if (!code) s->send_(Imported);
                else if (code==4) MessageBoxW(hwnd,L"These preset folders already exist. HexEn left them unchanged. "
                                                   L"Choose a different model or check the models folder.",
                                              L"HexEn setup",MB_ICONINFORMATION);
                else if (code!=3) MessageBoxW(hwnd,L"Import did not finish. Check the setup console and try Import weights again.",
                                              L"HexEn setup",MB_ICONWARNING);
            }
            return 0;
        }
        if (msg==reveal) { s->refresh(); s->send_(Reveal); return 0; }
        if (msg==WM_CLOSE) { s->send_(Exit); return 0; }
        if (msg==notify) {
            const UINT event=LOWORD(lp);
            if (event==NIN_SELECT || event==NIN_KEYSELECT || (!s->version4_ && event==WM_LBUTTONUP))
                s->send_(Panel);
            if (!s->version4_ && event==WM_RBUTTONUP) s->menu({-1,-1});
            if (event==WM_CONTEXTMENU) s->menu({short(LOWORD(wp)),short(HIWORD(wp))});
            return 0;
        }
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
};

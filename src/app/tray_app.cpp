#include "app/tray_app.h"
#include "app/vitool_tray.h"

#include "app/resource.h"
#include "app/settings_dialog.h"
#include "app/theme.h"
#include "core/paths.h"

#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>

namespace vela {

namespace {

constexpr UINT WM_APP_TRAY = WM_APP + 10;
constexpr UINT WM_APP_OPEN_PANEL = WM_APP + 14;

constexpr UINT_PTR kSampleTimer = 1;
constexpr UINT_PTR kViewSyncTimer = 2;
constexpr UINT kPanelIntervalMs = 1000;
constexpr UINT kViewSyncDelayMs = 400;

enum MenuId {
    kMenuOpen = 1,
    kMenuFloating,
    kMenuTaskbar,
    kMenuSettings,
    kMenuAutostart,
    kMenuExit,
};

// Gives memory used by a window back to the system once Vela is idle again.
void TrimWorkingSet() { SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1)); }

}  // namespace

bool TrayApp::Initialize(HINSTANCE instance, bool startedAtSignIn) {
    instance_ = instance;
    settings_ = Settings::Load();

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = kTrayWindowClass;
    if (!RegisterClassExW(&wc)) return false;
    // A hidden top-level window rather than a message-only one: it must
    // receive the TaskbarCreated broadcast, and the installer finds it by class.
    window_ = CreateWindowExW(0, kTrayWindowClass, L"Vela System Monitor", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, this);
    if (!window_) return false;

    taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarCreated");
    // No sampling while the screen is off: nobody can see it.
    displayNotification_ = RegisterPowerSettingNotification(window_, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    EnableDarkMenus();
    panel_.onClosed = [this] {
        processSampler_.Reset();
        RestartTimer();
        TrimWorkingSet();
    };
    panel_.onSettings = [this] { PostMessageW(window_, WM_COMMAND, kMenuSettings, 0); };

    floating_.onMoved = [this](POINT position) {
        settings_.floatingPosition = position;
        settings_.Save();
    };
    floating_.onMenu = [this](POINT point) { ShowTrayMenu(point); };
    floating_.onOpenPanel = [this] { TogglePanel(); };

    snapshot_ = sampler_.Sample();
    AddTrayIcon();
    ApplyMiniViews();
    RestartTimer();

    if (ConsumeFirstRun()) {
        PostMessageW(window_, WM_APP_OPEN_PANEL, 0, 0);
    } else if (!startedAtSignIn) {
        Notify(L"Vela is running in the notification area. Click its icon to see your system at a glance.");
    }
    TrimWorkingSet();
    return true;
}

TrayApp::~TrayApp() {
    if (currentIcon_) DestroyIcon(currentIcon_);
}

// --- Tray icon ---------------------------------------------------------------

void TrayApp::AddTrayIcon() {
    icon_ = {sizeof(icon_)};
    icon_.hWnd = window_;
    icon_.uID = 1;
    icon_.uFlags = NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    icon_.uCallbackMessage = WM_APP_TRAY;
    tooltip_ = TooltipText(snapshot_);
    wcsncpy_s(icon_.szTip, tooltip_.c_str(), _TRUNCATE);
    vitool_tray::NotifyIcon(NIM_ADD, &icon_);
    icon_.uVersion = NOTIFYICON_VERSION_4;
    vitool_tray::NotifyIcon(NIM_SETVERSION, &icon_);
    UpdateTrayIcon(true);
}

void TrayApp::UpdateTrayIcon(bool force) {
    const int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForWindow(window_));
    const TrayIconState state =
        MakeTrayIconState(settings_.trayIcon, size, IsTaskbarLight(), snapshot_.cpuPercent, snapshot_.MemoryPercent());
    if (!force && state == iconState_) return;
    HICON icon = CreateTrayIcon(state);
    if (!icon) return;
    iconState_ = state;
    NOTIFYICONDATAW data{sizeof(data)};
    data.hWnd = window_;
    data.uID = icon_.uID;
    data.uFlags = NIF_ICON;
    data.hIcon = icon;
    vitool_tray::NotifyIcon(NIM_MODIFY, &data);
    if (currentIcon_) DestroyIcon(currentIcon_);
    currentIcon_ = icon;
    icon_.hIcon = icon;
}

void TrayApp::ShowTrayMenu(POINT point) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kMenuOpen, L"Open Vela");
    AppendMenuW(menu, MF_STRING | (settings_.floating ? MF_CHECKED : 0), kMenuFloating, L"Floating widget");
    AppendMenuW(menu, MF_STRING | (settings_.taskbar ? MF_CHECKED : 0), kMenuTaskbar, L"Show on taskbar");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuSettings, L"Settings");
    AppendMenuW(menu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : 0), kMenuAutostart, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit Vela");
    SetMenuDefaultItem(menu, kMenuOpen, FALSE);

    // Required so the menu closes when clicking elsewhere.
    SetForegroundWindow(window_);
    const UINT command = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, point.x, point.y, window_, nullptr);
    DestroyMenu(menu);
    switch (command) {
        case kMenuOpen: ShowPanel(); break;
        case kMenuFloating:
        case kMenuTaskbar: {
            Settings settings = settings_;
            bool& option = command == kMenuFloating ? settings.floating : settings.taskbar;
            option = !option;
            std::wstring error;
            if (!ApplySettings(settings, IsAutostartEnabled(), error)) Notify(error);
            break;
        }
        case kMenuSettings: OpenSettings(); break;
        case kMenuAutostart: ToggleAutostart(); break;
        case kMenuExit: Exit(); break;
    }
}

void TrayApp::Notify(const std::wstring& message, bool warning) {
    if (!warning) alertView_ = PanelView::Overview;
    NOTIFYICONDATAW data{sizeof(data)};
    data.hWnd = window_;
    data.uID = icon_.uID;
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = (warning ? NIIF_WARNING : NIIF_INFO) | NIIF_RESPECT_QUIET_TIME;
    wcscpy_s(data.szInfoTitle, L"Vela System Monitor");
    wcsncpy_s(data.szInfo, message.c_str(), _TRUNCATE);
    vitool_tray::NotifyIcon(NIM_MODIFY, &data);
}

void TrayApp::TogglePanel() {
    if (panel_.IsOpen()) {
        panel_.Close();
    } else if (!panel_.JustClosed()) {
        // Otherwise the click on the icon took focus from the panel and closed it already.
        ShowPanel();
    }
}

void TrayApp::ShowPanel(PanelView view) {
    if (exiting_) return;
    if (panel_.IsOpen()) {
        SetForegroundWindow(panel_.window());
        return;
    }
    NOTIFYICONIDENTIFIER id{sizeof(id), window_, icon_.uID};
    RECT anchor;
    if (FAILED(Shell_NotifyIconGetRect(&id, &anchor))) {
        POINT cursor;
        GetCursorPos(&cursor);
        anchor = {cursor.x, cursor.y, cursor.x + 1, cursor.y + 1};
    }
    ReadSnapshot(true);
    panel_.Show(instance_, anchor, snapshot_, settings_.panelMetrics, settings_.graphs ? &history_ : nullptr, view);
    // The first reading, so the top lists are ready a second later.
    if (panel_.IsOpen()) processSampler_.Sample(gpuSampler_.IsOpen() ? &gpuByProcess_ : nullptr);
    RestartTimer();
}

// --- Sampling ------------------------------------------------------------------

void TrayApp::RestartTimer() {
    KillTimer(window_, kSampleTimer);
    if (!displayOn_ || exiting_) return;
    const UINT interval = panel_.IsOpen() ? kPanelIntervalMs : settings_.intervalSeconds * 1000;
    // A generous tolerance lets Windows batch the wake-up with other timers.
    SetCoalescableTimer(window_, kSampleTimer, interval, nullptr, interval / 4);
}

bool TrayApp::NeedsGpu(bool panelOpen) const {
    if (!HasGpu()) return false;
    if (settings_.alerts) return true;
    if (panelOpen && (settings_.panelMetrics & metric::kGpu)) return true;
    return (settings_.floating || settings_.taskbar) && (settings_.miniMetrics & metric::kGpu);
}

void TrayApp::ReadSnapshot(bool panelOpen) {
    snapshot_ = sampler_.Sample();
    if (NeedsGpu(panelOpen)) {
        snapshot_.gpu = gpuSampler_.Sample(panelOpen ? &gpuByProcess_ : nullptr);
    } else if (gpuSampler_.IsOpen()) {
        gpuSampler_.Close();
        gpuByProcess_ = {};
    }
    if (!panelOpen) gpuByProcess_ = {};
    history_.Push(snapshot_);
}

void TrayApp::CheckAlerts() {
    if (!settings_.alerts) return;
    const uint32_t metric = alerts_.Update(snapshot_, GetTickCount64());
    if (!metric) return;
    const wchar_t* name = metric == metric::kCpu ? L"CPU" : metric == metric::kGpu ? L"GPU" : L"Memory";
    alertView_ = metric == metric::kCpu ? PanelView::Cpu : metric == metric::kGpu ? PanelView::Gpu : PanelView::Memory;
    Notify(std::wstring(name) + L" has been at 90% or more for a while. Click to see what is using it.", true);
}

void TrayApp::Sample() {
    ReadSnapshot(panel_.IsOpen());
    CheckAlerts();
    UpdateTrayIcon(false);
    std::wstring tooltip = TooltipText(snapshot_);
    if (tooltip != tooltip_) {
        tooltip_ = std::move(tooltip);
        NOTIFYICONDATAW data{sizeof(data)};
        data.hWnd = window_;
        data.uID = icon_.uID;
        data.uFlags = NIF_TIP | NIF_SHOWTIP;
        wcsncpy_s(data.szTip, tooltip_.c_str(), _TRUNCATE);
        vitool_tray::NotifyIcon(NIM_MODIFY, &data);
    }
    // Processes are only read while the panel is open.
    if (panel_.IsOpen()) panel_.Update(snapshot_, processSampler_.Sample(gpuSampler_.IsOpen() ? &gpuByProcess_ : nullptr));
    if (settings_.floating || settings_.taskbar) {
        const MiniLines lines = MiniText(snapshot_, MiniMetrics());
        const MiniLines widest = WidestMiniText(MiniMetrics());
        // Also opens it again when another program closed it.
        if (settings_.floating) floating_.Show(instance_, settings_.floatingPosition, lines, widest);
        // Also recovers a view whose taskbar was replaced.
        SyncTaskbarViews(lines, widest);
    }
}

uint32_t TrayApp::MiniMetrics() const {
    // No room is kept for a battery this PC does not have.
    uint32_t metrics = settings_.miniMetrics;
    if (!snapshot_.battery.present) metrics &= ~metric::kBattery;
    if (!HasGpu()) metrics &= ~metric::kGpu;
    return metrics ? metrics : metric::kCpu;
}

void TrayApp::ApplyMiniViews() {
    if (exiting_) return;
    const MiniLines lines = MiniText(snapshot_, MiniMetrics());
    const MiniLines widest = WidestMiniText(MiniMetrics());
    if (settings_.floating) {
        floating_.Show(instance_, settings_.floatingPosition, lines, widest);
    } else {
        floating_.Close();
    }
    SyncTaskbarViews(lines, widest);
}

void TrayApp::SyncTaskbarViews(const MiniLines& lines, const MiniLines& widest) {
    // Opening, moving and closing views sends messages to Explorer, and other
    // messages can arrive meanwhile: never start again halfway through.
    if (exiting_ || syncingViews_) return;
    syncingViews_ = true;

    std::vector<HWND> chosen;
    if (settings_.taskbar) {
        const std::vector<HWND> taskbars = FindTaskbars();
        for (size_t i = 0; i < taskbars.size() && i < 32; ++i) {
            // Si la pantalla elegida ya no está conectada, se usa la principal.
            const bool fallback = i == 0 && !(settings_.taskbarScreens & ((1ull << taskbars.size()) - 1));
            if (((settings_.taskbarScreens >> i) & 1) || fallback) chosen.push_back(taskbars[i]);
        }
    }

    std::erase_if(taskbarViews_, [&](const std::unique_ptr<TaskbarView>& view) {
        return !view->IsOpen() || std::find(chosen.begin(), chosen.end(), view->taskbar()) == chosen.end();
    });
    for (HWND taskbar : chosen) {
        auto existing = std::find_if(taskbarViews_.begin(), taskbarViews_.end(),
                                     [&](const auto& view) { return view->taskbar() == taskbar; });
        if (existing != taskbarViews_.end()) {
            (*existing)->Show(instance_, taskbar, lines, widest, settings_.taskbarSpot, settings_.taskbarOffset);
            continue;
        }
        auto view = std::make_unique<TaskbarView>();
        view->onMenu = [this](POINT point) { ShowTrayMenu(point); };
        view->onOpenPanel = [this] { TogglePanel(); };
        view->onPlaced = [this](TaskbarSpot spot, int offset) {
            settings_.taskbarSpot = spot;
            settings_.taskbarOffset = offset;
            settings_.Save();
            for (auto& other : taskbarViews_) other->SetSpot(spot, offset);
        };
        if (view->Show(instance_, taskbar, lines, widest, settings_.taskbarSpot, settings_.taskbarOffset)) {
            taskbarViews_.push_back(std::move(view));
        }
    }
    syncingViews_ = false;
}

void TrayApp::ScheduleViewSync() {
    // Again a little later: Explorer can take a while to settle after a game
    // changes the resolution. Each new change starts the wait over.
    viewSyncsLeft_ = 3;
    SetTimer(window_, kViewSyncTimer, kViewSyncDelayMs, nullptr);
}

// --- Settings ----------------------------------------------------------------

bool TrayApp::ApplySettings(const Settings& settings, bool autostart, std::wstring& error) {
    // Switched on again: what was high back then does not count.
    if (settings.alerts && !settings_.alerts) alerts_.Reset();
    settings_ = settings;
    if (!settings_.Save()) {
        error = L"Could not save the settings.";
        return false;
    }
    if (autostart != IsAutostartEnabled() && !SetAutostartEnabled(autostart, ExecutablePath().wstring())) {
        error = L"Could not change Start with Windows.";
        return false;
    }
    UpdateTrayIcon(true);
    ApplyMiniViews();
    if (settings_.taskbar && taskbarViews_.empty()) {
        Notify(L"Vela could not find the taskbar to show its numbers there.");
    }
    RestartTimer();
    return true;
}

void TrayApp::OpenSettings() {
    panel_.Close();
    // The widget, the taskbar view and the menu still work while it is open.
    ShowSettingsDialog(instance_, window_, settings_,
                       [this, before = settings_, autostartBefore = IsAutostartEnabled()](
                           const Settings& settings, bool autostart, std::wstring& error) mutable {
                           const Settings merged = MergeSettings(before, settings, settings_);
                           before = settings;
                           return ApplySettings(merged, autostart == autostartBefore ? IsAutostartEnabled() : autostart, error);
                       });
    TrimWorkingSet();
}

void TrayApp::ToggleAutostart() {
    if (!SetAutostartEnabled(!IsAutostartEnabled(), ExecutablePath().wstring())) {
        Notify(L"Could not change Start with Windows.");
    }
}

void TrayApp::Exit() {
    exiting_ = true;
    panel_.onClosed = nullptr;
    panel_.Close();
    floating_.Close();
    // Mid-sync the list is in use; its views close with the app.
    if (!syncingViews_) taskbarViews_.clear();
    KillTimer(window_, kSampleTimer);
    KillTimer(window_, kViewSyncTimer);
    if (displayNotification_) UnregisterPowerSettingNotification(displayNotification_);
    displayNotification_ = nullptr;
    vitool_tray::NotifyIcon(NIM_DELETE, &icon_);
    DestroyWindow(window_);
}

// --- Window procedure ----------------------------------------------------------

LRESULT CALLBACK TrayApp::WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* app = static_cast<TrayApp*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        app->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    auto* app = reinterpret_cast<TrayApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    return app ? app->HandleMessage(message, wParam, lParam) : DefWindowProcW(window, message, wParam, lParam);
}

LRESULT TrayApp::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    if (vitool_tray::HandleMessage(message, wParam)) return 0;
    if (message == taskbarCreatedMessage_ && taskbarCreatedMessage_ != 0) {
        // Explorer restarted: a new taskbar, so the taskbar view moves into it.
        AddTrayIcon();
        ScheduleViewSync();
        return 0;
    }
    switch (message) {
        case WM_TIMER:
            if (wParam == kSampleTimer) Sample();
            if (wParam == kViewSyncTimer) {
                if (--viewSyncsLeft_ <= 0) KillTimer(window_, kViewSyncTimer);
                ApplyMiniViews();
            }
            return 0;
        case WM_APP_TRAY:
            switch (LOWORD(lParam)) {
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    TogglePanel();
                    break;
                case NIN_BALLOONUSERCLICK:
                    ShowPanel(alertView_);
                    break;
                case WM_CONTEXTMENU:
                    ShowTrayMenu({GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
                    break;
            }
            return 0;
        case WM_COMMAND:
            if (LOWORD(wParam) == kMenuSettings) OpenSettings();
            return 0;
        case WM_APP_OPEN_PANEL:
        case WM_APP_ALREADY_RUNNING:
            ShowPanel();
            return 0;
        case WM_POWERBROADCAST:
            if (wParam == PBT_POWERSETTINGCHANGE) {
                const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
                if (setting->PowerSetting == GUID_CONSOLE_DISPLAY_STATE && setting->DataLength >= sizeof(DWORD)) {
                    const bool on = *reinterpret_cast<const DWORD*>(setting->Data) != 0;
                    if (on != displayOn_) {
                        displayOn_ = on;
                        if (on) Sample();
                        RestartTimer();
                    }
                }
            }
            return TRUE;
        case WM_SETTINGCHANGE:
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
            // Light or dark taskbar, or a new icon size.
            UpdateTrayIcon(true);
            // Una pantalla conectada o quitada cambia las barras de tareas.
            // Not from here: this message can arrive while the views are being
            // moved, and Explorer has not resized its taskbars yet.
            if (message == WM_DISPLAYCHANGE) ScheduleViewSync();
            if (!syncingViews_) {
                for (auto& view : taskbarViews_) view->Redraw();
            }
            return 0;
        case WM_CLOSE:  // Sent by the installer before upgrading or uninstalling.
        case WM_ENDSESSION:
            if (message == WM_CLOSE || wParam) Exit();
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window_, message, wParam, lParam);
}

}  // namespace vela

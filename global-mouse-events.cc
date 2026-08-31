#define WIN32_LEAN_AND_MEAN 1
#include <napi.h>
#include <windows.h>
#include <string>
#include <iostream>
#include <atomic>

Napi::ThreadSafeFunction _tsfn;
HANDLE _hThread;
std::atomic_bool captureMouseMove = false;
// PostThreadMessage races with the actual thread; we'll get a thread ID
// and won't be able to post to it because it's "invalid" during the early
// lifecycle of the thread. To ensure that immediate pauses don't get dropped,
// we'll use this flag instead of distinct message IDs.
std::atomic_bool installEventHook = false;
DWORD dwThreadID = 0;

struct MouseEventContext {
    public:
        int nCode;
        WPARAM wParam;
        LONG ptX;
        LONG ptY;
        DWORD mouseData;
};

void onMainThread(Napi::Env env, Napi::Function function, MouseEventContext *pMouseEvent) {
    auto nCode = pMouseEvent->nCode;
    auto wParam = pMouseEvent->wParam;
    auto ptX = pMouseEvent->ptX;
    auto ptY = pMouseEvent->ptY;
    auto nMouseData = pMouseEvent->mouseData;

    delete pMouseEvent;

    if (nCode >= 0) {
        auto name = "";
        auto button = -1;

        // Isolate mouse movement, as it's more CPU intensive
        if (wParam == WM_MOUSEMOVE) {
            // Is mouse movement
            if(captureMouseMove.load()) {
                name = "mousemove";
            }
        } else {
            // Is not mouse movement

            // Determine event type
            if (wParam == WM_LBUTTONUP || wParam == WM_RBUTTONUP || wParam == WM_MBUTTONUP || wParam == WM_XBUTTONUP) {
                name = "mouseup";
            } else if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN || wParam == WM_XBUTTONDOWN) {
                name = "mousedown";
            } else if (wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL) {
                name = "mousewheel";
            }

            // Determine button
            if (wParam == WM_LBUTTONUP || wParam == WM_LBUTTONDOWN) {
                button = 1;
            } else if (wParam == WM_RBUTTONUP || wParam == WM_RBUTTONDOWN) {
                button = 2;
            } else if (wParam == WM_MBUTTONUP || wParam == WM_MBUTTONDOWN) {
                button = 3;
            } else if (wParam == WM_MOUSEWHEEL) {
                button = 0;
            } else if (wParam == WM_MOUSEHWHEEL) {
                button = 1;
            }
        }

        // Only proceed if an event was identified
        if (name != "") {
            Napi::HandleScope scope(env);

            auto x = Napi::Number::New(env, ptX);
            auto y = Napi::Number::New(env, ptY);

            auto mouseData = Napi::Number::New(env, nMouseData);

            // Yell back to NodeJS
            function.Call(env.Global(),
                    {Napi::String::New(env, name), x, y,
                     Napi::Number::New(env, button), mouseData});
        }
    }
}

// Queues one event for the JS thread. Field meanings intentionally mirror the
// previous WH_MOUSE_LL implementation (WM_* ids, MSLLHOOKSTRUCT-style HIWORD
// packing in mouseData) so onMainThread and the JS wrapper stay unchanged.
void emitMouseEvent(UINT wmMessage, DWORD mouseData, const POINT& pt) {
    auto pMouseEvent = new MouseEventContext();
    pMouseEvent->nCode = 0;
    pMouseEvent->wParam = wmMessage;
    pMouseEvent->ptX = pt.x;
    pMouseEvent->ptY = pt.y;
    pMouseEvent->mouseData = mouseData;

    if (_tsfn.NonBlockingCall(pMouseEvent, onMainThread) != napi_ok) {
        // Queue full (JS thread busy): drop the event instead of leaking it.
        delete pMouseEvent;
    }
}

// Receives WM_INPUT for the raw mouse registration. Raw Input is an observer:
// unlike a low-level hook, the system never waits on this window to deliver
// input anywhere else, so a slow consumer can only delay its own events -
// never the system cursor.
LRESULT CALLBACK RawInputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_INPUT) {
        RAWINPUT input;
        UINT size = sizeof(input);

        // Filter only on dwType. Precision-touchpad scrolling and
        // SendInput-injected events arrive with header.hDevice == NULL and
        // must not be rejected.
        if (GetRawInputData((HRAWINPUT)lParam, RID_INPUT, &input, &size,
                            sizeof(RAWINPUTHEADER)) != (UINT)-1
            && input.header.dwType == RIM_TYPEMOUSE) {

            const RAWMOUSE& mouse = input.data.mouse;
            const USHORT flags = mouse.usButtonFlags;
            const bool wantMove = captureMouseMove.load();

            // A single packet can carry motion and button/wheel changes together.
            if (flags != 0 || wantMove) {
                POINT pt = { 0, 0 };

                // Raw packets carry relative motion, so the absolute position
                // comes from the cursor. On failure (e.g. secure desktop
                // transitions), emit nothing rather than garbage coordinates.
                if (GetCursorPos(&pt)) {

                    if (flags & RI_MOUSE_LEFT_BUTTON_DOWN)   emitMouseEvent(WM_LBUTTONDOWN, 0, pt);
                    if (flags & RI_MOUSE_LEFT_BUTTON_UP)     emitMouseEvent(WM_LBUTTONUP, 0, pt);
                    if (flags & RI_MOUSE_RIGHT_BUTTON_DOWN)  emitMouseEvent(WM_RBUTTONDOWN, 0, pt);
                    if (flags & RI_MOUSE_RIGHT_BUTTON_UP)    emitMouseEvent(WM_RBUTTONUP, 0, pt);
                    if (flags & RI_MOUSE_MIDDLE_BUTTON_DOWN) emitMouseEvent(WM_MBUTTONDOWN, 0, pt);
                    if (flags & RI_MOUSE_MIDDLE_BUTTON_UP)   emitMouseEvent(WM_MBUTTONUP, 0, pt);

                    // XBUTTON1/2 are packed into the HIWORD of mouseData,
                    // matching MSLLHOOKSTRUCT for WM_XBUTTON* messages.
                    if (flags & RI_MOUSE_BUTTON_4_DOWN)      emitMouseEvent(WM_XBUTTONDOWN, 1 << 16, pt);
                    if (flags & RI_MOUSE_BUTTON_4_UP)        emitMouseEvent(WM_XBUTTONUP, 1 << 16, pt);
                    if (flags & RI_MOUSE_BUTTON_5_DOWN)      emitMouseEvent(WM_XBUTTONDOWN, 2 << 16, pt);
                    if (flags & RI_MOUSE_BUTTON_5_UP)        emitMouseEvent(WM_XBUTTONUP, 2 << 16, pt);

                    // usButtonData holds the signed 16-bit wheel delta; shift
                    // it into the HIWORD to match MSLLHOOKSTRUCT.mouseData.
                    if (flags & RI_MOUSE_WHEEL)
                        emitMouseEvent(WM_MOUSEWHEEL,  ((DWORD)mouse.usButtonData) << 16, pt);
                    if (flags & RI_MOUSE_HWHEEL)
                        emitMouseEvent(WM_MOUSEHWHEEL, ((DWORD)mouse.usButtonData) << 16, pt);

                    if (wantMove) {
                        // Motion detection must respect the device's coordinate
                        // mode: absolute-mode packets (RDP, tablets, VMs) carry
                        // a position even for button-only changes, so compare
                        // against the previous position instead of testing for
                        // nonzero. This wndproc runs on a single thread, so
                        // statics are safe.
                        static LONG lastAbsX = -1, lastAbsY = -1;
                        bool moved;
                        if (mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
                            moved = (mouse.lLastX != lastAbsX || mouse.lLastY != lastAbsY);
                            lastAbsX = mouse.lLastX;
                            lastAbsY = mouse.lLastY;
                        } else {
                            moved = (mouse.lLastX != 0 || mouse.lLastY != 0);
                        }
                        if (moved) emitMouseEvent(WM_MOUSEMOVE, 0, pt);
                    }
                }
            }
        }
    }

    // For WM_INPUT, DefWindowProc is required so the system can free the raw
    // input buffers; for everything else it is ordinary default handling.
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

bool setRawInputRegistration(HWND hwnd, bool enable) {
    RAWINPUTDEVICE rid;
    rid.usUsagePage = 0x01;                    // HID_USAGE_PAGE_GENERIC
    rid.usUsage = 0x02;                        // HID_USAGE_GENERIC_MOUSE
    rid.dwFlags = enable ? RIDEV_INPUTSINK : RIDEV_REMOVE;
    rid.hwndTarget = enable ? hwnd : NULL;     // RIDEV_REMOVE requires NULL

    return RegisterRawInputDevices(&rid, 1, sizeof(rid)) != FALSE;
}

DWORD WINAPI MouseHookThread(LPVOID lpParam) {
    // Message-only window: never rendered, exists solely to receive WM_INPUT.
    // The class name is PID-qualified so two processes can never collide.
    wchar_t className[64];
    wsprintfW(className, L"GlobalMouseEventsRawInput_%lu", GetCurrentProcessId());

    WNDCLASSW wc = {};
    wc.lpfnWndProc = RawInputWndProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = className;
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, className, L"", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, NULL, wc.hInstance, NULL);

    bool registered = (hwnd != NULL && installEventHook.load())
        ? setRawInputRegistration(hwnd, true)
        : false;

    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_USER) {
            // Doorbell from pauseMouseEvents/resumeMouseEvents. The flag is
            // the source of truth, so bursts of pause/resume coalesce safely.
            const bool wanted = installEventHook.load();
            if (hwnd != NULL && wanted != registered) {
                if (setRawInputRegistration(hwnd, wanted)) {
                    registered = wanted;
                }
            }
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessage(&msg);   // Routes WM_INPUT to RawInputWndProc
    }

    if (registered && hwnd != NULL) setRawInputRegistration(hwnd, false);
    if (hwnd != NULL) DestroyWindow(hwnd);
    UnregisterClassW(className, wc.hInstance);

    _tsfn.Release();
    return GetLastError();
}

Napi::Boolean createMouseHook(const Napi::CallbackInfo &info) {
    _hThread = CreateThread(NULL, 0, MouseHookThread, NULL, CREATE_SUSPENDED, &dwThreadID);
    _tsfn = Napi::ThreadSafeFunction::New(
        info.Env(),
        info[0].As<Napi::Function>(),
        "WH_MOUSE_LL Hook Thread",
        512,
        1,
        [] ( Napi::Env ) { CloseHandle(_hThread); }
    );

    ResumeThread(_hThread);
    return Napi::Boolean::New(info.Env(), true);
}

void enableMouseMove(const Napi::CallbackInfo &info) {
    captureMouseMove = true;
}

void disableMouseMove(const Napi::CallbackInfo &info) {
    captureMouseMove = false;
}

Napi::Boolean pauseMouseEvents(const Napi::CallbackInfo &info) {
    BOOL bDidPost = FALSE;
    if (dwThreadID != 0) {
        installEventHook = false;
        bDidPost = PostThreadMessageW(dwThreadID, WM_USER, NULL, NULL);
    }
    return Napi::Boolean::New(info.Env(), bDidPost);
}

Napi::Boolean resumeMouseEvents(const Napi::CallbackInfo &info) {
    BOOL bDidPost = FALSE;
    if (dwThreadID != 0) {
        installEventHook = true;
        bDidPost = PostThreadMessageW(dwThreadID, WM_USER, NULL, NULL);
    }
    return Napi::Boolean::New(info.Env(), bDidPost);
}

Napi::Object Init(Napi::Env env, Napi::Object exports) {
    exports.Set(Napi::String::New(env, "createMouseHook"),
                Napi::Function::New(env, createMouseHook));

    exports.Set(Napi::String::New(env, "enableMouseMove"),
                Napi::Function::New(env, enableMouseMove));

    exports.Set(Napi::String::New(env, "disableMouseMove"),
                Napi::Function::New(env, disableMouseMove));

    exports.Set(Napi::String::New(env, "pauseMouseEvents"),
                Napi::Function::New(env, pauseMouseEvents));

    exports.Set(Napi::String::New(env, "resumeMouseEvents"),
                Napi::Function::New(env, resumeMouseEvents));

    return exports;
}

NODE_API_MODULE(NODE_GYP_MODULE_NAME, Init)

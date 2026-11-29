// Windows backend for GlobalHotkey.
//
// Combo mode: Win32 RegisterHotKey + a Qt native event filter for WM_HOTKEY.
// Modifier-tap mode: bare modifiers can't be registered as hotkeys, so a
// WH_KEYBOARD_LL low-level hook watches for the target modifier being
// pressed and released with no other key in between. No permission needed.
#include "globalhotkey.h"
#include "globalhotkey_tap.h"

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>

// windows.h defines min/max macros that break std::min and friends.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace {

constexpr int kHotKeyId = 0x5746; // 'WF'

int winVirtualKey(Qt::Key key)
{
    if (key >= Qt::Key_A && key <= Qt::Key_Z)
        return 'A' + (key - Qt::Key_A);
    if (key >= Qt::Key_0 && key <= Qt::Key_9)
        return '0' + (key - Qt::Key_0);
    if (key >= Qt::Key_F1 && key <= Qt::Key_F12)
        return VK_F1 + (key - Qt::Key_F1);

    switch (key) {
    case Qt::Key_Space: return VK_SPACE;
    case Qt::Key_Left:  return VK_LEFT;
    case Qt::Key_Right: return VK_RIGHT;
    case Qt::Key_Up:    return VK_UP;
    case Qt::Key_Down:  return VK_DOWN;
    default: return -1;
    }
}

UINT winModifiers(Qt::KeyboardModifiers mods)
{
    UINT native = MOD_NOREPEAT;
    if (mods & Qt::ControlModifier) native |= MOD_CONTROL;
    if (mods & Qt::ShiftModifier)   native |= MOD_SHIFT;
    if (mods & Qt::AltModifier)     native |= MOD_ALT;
    if (mods & Qt::MetaModifier)    native |= MOD_WIN;
    return native;
}

DWORD modKeyVk(GlobalHotkey::ModKey key)
{
    switch (key) {
    case GlobalHotkey::ModKey::RightCmd:   return VK_RWIN;
    case GlobalHotkey::ModKey::RightAlt:   return VK_RMENU;
    case GlobalHotkey::ModKey::RightShift: return VK_RSHIFT;
    case GlobalHotkey::ModKey::RightCtrl:  return VK_RCONTROL;
    case GlobalHotkey::ModKey::LeftCmd:    return VK_LWIN;
    case GlobalHotkey::ModKey::LeftAlt:    return VK_LMENU;
    case GlobalHotkey::ModKey::LeftShift:  return VK_LSHIFT;
    case GlobalHotkey::ModKey::LeftCtrl:   return VK_LCONTROL;
    }
    return 0;
}

// On AltGr layouts Windows sends a fake Left Ctrl press ahead of Right Alt.
// It carries this scan code instead of Left Ctrl's plain 0x1D.
constexpr DWORD kAltGrFakeCtrlScanCode = 0x21D;

// True when a modifier other than `tapVk` is physically held. With Right Alt
// as the trigger, Left Ctrl is skipped while it is only AltGr's fake press.
bool otherModifierHeld(DWORD tapVk, bool altGrCtrlDown)
{
    for (DWORD vk : {VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL,
                     VK_LMENU, VK_RMENU, VK_LWIN, VK_RWIN}) {
        if (vk == tapVk || (vk == VK_LCONTROL && tapVk == VK_RMENU && altGrCtrlDown))
            continue;
        if (GetAsyncKeyState(int(vk)) & 0x8000)
            return true;
    }
    return false;
}

} // namespace

struct GlobalHotkey::Impl : public QAbstractNativeEventFilter
{
    GlobalHotkey *owner = nullptr;
    bool comboRegistered = false;
    bool filterInstalled = false;

    HHOOK hook = nullptr;
    DWORD tapVk = 0;
    ModifierTapDetector tapDetector;
    bool altGrCtrlDown = false;

    // WH_KEYBOARD_LL callbacks get no user pointer — single-instance static.
    static Impl *s_instance;

    bool nativeEventFilter(const QByteArray &eventType, void *message, qintptr *) override
    {
        if (eventType != "windows_generic_MSG")
            return false;
        const MSG *msg = static_cast<const MSG *>(message);
        if (msg->message == WM_HOTKEY && msg->wParam == kHotKeyId) {
            emit owner->activated();
            return true;
        }
        return false;
    }

    static LRESULT CALLBACK hookProc(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code == HC_ACTION && s_instance && s_instance->hook) {
            auto *kb = reinterpret_cast<KBDLLHOOKSTRUCT *>(lParam);

            // Ignore synthetic input, including the keystrokes this app
            // sends itself when typing a transcript into another window.
            if (kb->flags & LLKHF_INJECTED)
                return CallNextHookEx(nullptr, code, wParam, lParam);

            const bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            const bool up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);

            if (kb->vkCode == VK_LCONTROL)
                s_instance->altGrCtrlDown = down && kb->scanCode == kAltGrFakeCtrlScanCode;

            // kb->time is the tick count in ms. The hook runs before the
            // key's async state is updated, so a target key that already
            // reads as down is an auto-repeat keydown. Those keep the first
            // press time, so a long hold is not a tap however it ends.
            if (kb->vkCode == s_instance->tapVk) {
                if (down) {
                    s_instance->tapDetector.press(
                        kb->time, otherModifierHeld(s_instance->tapVk, s_instance->altGrCtrlDown),
                        (GetAsyncKeyState(int(s_instance->tapVk)) & 0x8000) != 0);
                } else if (up && s_instance->tapDetector.release(kb->time)) {
                    // Hook runs on the GUI thread's message loop, but keep
                    // the emission out of the hook callback itself.
                    QMetaObject::invokeMethod(s_instance->owner, "activated",
                                              Qt::QueuedConnection);
                }
            } else if (down) {
                s_instance->tapDetector.cancel(); // chorded with something else
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }
};

GlobalHotkey::Impl *GlobalHotkey::Impl::s_instance = nullptr;

GlobalHotkey::GlobalHotkey(QObject *parent)
    : QObject(parent)
    , m_impl(new Impl)
{
    m_impl->owner = this;
    Impl::s_instance = m_impl;
}

GlobalHotkey::~GlobalHotkey()
{
    unregisterHotkey();
    if (m_impl->filterInstalled && QCoreApplication::instance())
        QCoreApplication::instance()->removeNativeEventFilter(m_impl);
    Impl::s_instance = nullptr;
    delete m_impl;
}

bool GlobalHotkey::needsAccessibility() const
{
    return false; // Windows needs no permission for the low level hook
}

bool GlobalHotkey::isSupported(const QKeySequence &seq)
{
    return winVirtualKey(seq[0].key()) >= 0;
}

bool GlobalHotkey::registerNative()
{
    if (m_tapMode) {
        m_impl->tapVk = modKeyVk(m_modKey);
        m_impl->tapDetector.reset();
        m_impl->altGrCtrlDown = false;
        m_impl->hook = SetWindowsHookExW(WH_KEYBOARD_LL, &Impl::hookProc,
                                         GetModuleHandleW(nullptr), 0);
        return m_impl->hook != nullptr;
    }

    const QKeyCombination combo = m_seq[0];
    const int vk = winVirtualKey(combo.key());
    if (vk < 0)
        return false;

    if (!RegisterHotKey(nullptr, kHotKeyId, winModifiers(combo.keyboardModifiers()), UINT(vk)))
        return false;
    m_impl->comboRegistered = true;

    if (!m_impl->filterInstalled) {
        QCoreApplication::instance()->installNativeEventFilter(m_impl);
        m_impl->filterInstalled = true;
    }
    return true;
}

void GlobalHotkey::unregisterNative()
{
    if (m_impl->comboRegistered) {
        UnregisterHotKey(nullptr, kHotKeyId);
        m_impl->comboRegistered = false;
    }
    if (m_impl->hook) {
        UnhookWindowsHookEx(m_impl->hook);
        m_impl->hook = nullptr;
    }
    m_impl->tapDetector.reset();
}

void GlobalHotkey::unregisterHotkey()
{
    unregisterNative();
    m_registered = false;
}

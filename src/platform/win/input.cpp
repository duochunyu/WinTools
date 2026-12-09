#include "platform/win/input.h"

#include <algorithm>

namespace wintools::platform::win
{

namespace
{

/// Moves the foreground to `target` and puts it back on destruction.
///
/// Restoring the focus is not politeness: the restore runs from the panel or a hotkey, so the
/// window the user was actually typing in is the one that must still have the keyboard afterwards.
class ForegroundSwap
{
public:
    explicit ForegroundSwap(HWND target)
        : m_previous(::GetForegroundWindow())
    {
        m_self = ::GetCurrentThreadId();
        if (m_previous != nullptr)
        {
            m_previousThread = ::GetWindowThreadProcessId(m_previous, nullptr);
        }

        // Without the attach, SetForegroundWindow is refused for a process that does not own the
        // current foreground - which a background tray process never does.
        if (m_previousThread != 0 && m_previousThread != m_self)
        {
            m_attached = ::AttachThreadInput(m_self, m_previousThread, TRUE) != FALSE;
        }

        // An iconic window takes no keys; restoring it is also what the user asked for anyway.
        if (::IsIconic(target))
        {
            ::ShowWindow(target, SW_RESTORE);
        }

        ::BringWindowToTop(target);
        m_focused = ::SetForegroundWindow(target) != FALSE;
    }

    ForegroundSwap(const ForegroundSwap&) = delete;
    ForegroundSwap& operator=(const ForegroundSwap&) = delete;

    ~ForegroundSwap()
    {
        if (m_previous != nullptr && ::IsWindow(m_previous) && m_previous != ::GetForegroundWindow())
        {
            ::SetForegroundWindow(m_previous);
        }

        if (m_attached)
        {
            ::AttachThreadInput(m_self, m_previousThread, FALSE);
        }
    }

    [[nodiscard]] bool Focused() const
    {
        return m_focused;
    }

private:
    HWND m_previous{};
    DWORD m_self{};
    DWORD m_previousThread{};
    bool m_attached{};
    bool m_focused{};
};

bool SendKeyTap(WORD virtualKey)
{
    INPUT events[2]{};

    events[0].type = INPUT_KEYBOARD;
    events[0].ki.wVk = virtualKey;

    events[1].type = INPUT_KEYBOARD;
    events[1].ki.wVk = virtualKey;
    events[1].ki.dwFlags = KEYEVENTF_KEYUP;

    // cbSize must be sizeof(INPUT) with the whole union - 40 bytes on 64-bit. A hand-rolled
    // structure that only carries KEYBDINPUT is 32 and SendInput rejects it with
    // ERROR_INVALID_PARAMETER (87), which looks exactly like a security block.
    return ::SendInput(std::size(events), events, sizeof(INPUT)) == std::size(events);
}

} // namespace

bool TapKeyWhileFocused(HWND window, WORD virtualKey)
{
    if (window == nullptr || !::IsWindow(window))
    {
        return false;
    }

    const ForegroundSwap swap(window);
    if (!swap.Focused())
    {
        return false;
    }

    if (!SendKeyTap(virtualKey))
    {
        return false;
    }

    // Let the target's message loop pick the key up before the focus is handed back; otherwise a
    // slow app can end up processing the tap after the user is already typing elsewhere.
    ::Sleep(60);
    return true;
}

} // namespace wintools::platform::win

#include "pch.h"
#include "MouseOperations.h"
#include "ServerSocket.h"

namespace
{
    bool SendMouseStatus(DWORD error)
    {
        const std::string payload = error == ERROR_SUCCESS
            ? "{\"ok\":true}"
            : "{\"ok\":false,\"error\":" + std::to_string(error) + "}";
        return CServerSocket::getInstance()->Send(Cpacket(PacketCommand::MouseEvent,
            reinterpret_cast<const BYTE*>(payload.data()), payload.size()));
    }

    DWORD MouseButtonFlag(MouseButton button, bool down)
    {
        switch (button)
        {
        case MouseButton::Left:
            return down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        case MouseButton::Right:
            return down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
        case MouseButton::Middle:
            return down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
        default:
            return 0;
        }
    }

    DWORD LastMouseError()
    {
        const DWORD error = GetLastError();
        return error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error;
    }
}

int MouseEvent()
{
    MOUSE mouse;
    if (!CServerSocket::getInstance()->GetMouseEvent(mouse))
    {
        return SendMouseStatus(ERROR_INVALID_DATA) ? 0 : -1;
    }
    //获取显示器边界
    const LONGLONG left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const LONGLONG top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const LONGLONG width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const LONGLONG height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (width <= 0 || height <= 0 || mouse.ptXY.x < left ||
        mouse.ptXY.x >= left + width || mouse.ptXY.y < top ||
        mouse.ptXY.y >= top + height)
    {
        return SendMouseStatus(ERROR_INVALID_PARAMETER) ? 0 : -1;
    }

    SetLastError(ERROR_SUCCESS);
    if (!SetCursorPos(mouse.ptXY.x, mouse.ptXY.y))
    {
        return SendMouseStatus(LastMouseError()) ? 0 : -1;
    }
    POINT actual{};
    SetLastError(ERROR_SUCCESS);
    if (!GetCursorPos(&actual))
    {
        return SendMouseStatus(LastMouseError()) ? 0 : -1;
    }
    if (actual.x != mouse.ptXY.x || actual.y != mouse.ptXY.y)
    {
        return SendMouseStatus(ERROR_INVALID_PARAMETER) ? 0 : -1;
    }
    if (mouse.mouseAction == MouseAction::Move)
    {
        return SendMouseStatus(ERROR_SUCCESS) ? 0 : -1;
    }

    const DWORD down = MouseButtonFlag(mouse.mouseButton, true);
    const DWORD up = MouseButtonFlag(mouse.mouseButton, false);
    INPUT inputs[4]{};
    UINT count = 0;
    switch (mouse.mouseAction)
    {
    case MouseAction::Click:
        inputs[count++].mi.dwFlags = down;
        inputs[count++].mi.dwFlags = up;
        break;
    case MouseAction::DoubleClick:
        inputs[count++].mi.dwFlags = down;
        inputs[count++].mi.dwFlags = up;
        inputs[count++].mi.dwFlags = down;
        inputs[count++].mi.dwFlags = up;
        break;
    case MouseAction::Down:
        inputs[count++].mi.dwFlags = down;
        break;
    case MouseAction::Up:
        inputs[count++].mi.dwFlags = up;
        break;
    default:
        return SendMouseStatus(ERROR_INVALID_DATA) ? 0 : -1;
    }

    for (UINT i = 0; i < count; ++i)
    {
        inputs[i].type = INPUT_MOUSE;
    }
    SetLastError(ERROR_SUCCESS);
    const UINT inserted = SendInput(count, inputs, sizeof(INPUT));
    if (inserted != count)
    {
        const DWORD error = LastMouseError();
        // Release a button if a partial click ended after its down event.
        if (inserted != 0 && inserted < count &&
            inputs[inserted - 1].mi.dwFlags == down)
        {
            INPUT release{};
            release.type = INPUT_MOUSE;
            release.mi.dwFlags = up;
            SendInput(1, &release, sizeof(INPUT));
        }
        return SendMouseStatus(error) ? 0 : -1;
    }

    return SendMouseStatus(ERROR_SUCCESS) ? 0 : -1;
}

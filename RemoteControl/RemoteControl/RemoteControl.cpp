// RemoteControl.cpp : 此文件包含 "main" 函数。程序执行将在此处开始并结束。
//

#include "pch.h"
#include "framework.h"
#include "RemoteControl.h"
#include "ServerSocket.h"
#include <direct.h>
#include <shellapi.h>

#ifdef _DEBUG
#define new DEBUG_NEW
#endif


// 唯一的应用程序对象

CWinApp theApp;

using namespace std;
void Dump(const BYTE* data, size_t size)
{
    if (data == nullptr && size != 0)
    {
        OutputDebugStringA("Dump: null data\n");
        return;
    }

    static const char hex[] = "0123456789ABCDEF";
    std::string text;
    for (size_t i = 0; i < size; ++i)
    {
        if (i != 0)
        {
            text += ' ';
        }
        text += hex[data[i] >> 4];
        text += hex[data[i] & 0x0F];
    }
    text += '\n';
    OutputDebugStringA(text.c_str());
}
namespace
{
    // Directory responses use UTF-8 JSON in the existing packet payload.
    bool SendDirectoryPayload(const std::string& payload)
    {
        const Cpacket response(PacketCommand::ListDirectory,
            reinterpret_cast<const BYTE*>(payload.data()), payload.size());
        return CServerSocket::getInstance()->Send(response);
    }
    //向客户端发送标记错误信息的数据包
    int SendDirectoryError(DWORD error)
    {
        const std::string payload =
            "{\"ok\":false,\"error\":" + std::to_string(error) + "}";
        return SendDirectoryPayload(payload) ? 0 : -1;
    }

    class DirectorySearch
    {
    public:
        explicit DirectorySearch(HANDLE handle) : m_handle(handle) {}
        ~DirectorySearch() { FindClose(m_handle); }
        DirectorySearch(const DirectorySearch&) = delete;
        DirectorySearch& operator=(const DirectorySearch&) = delete;

    private:
        HANDLE m_handle;
    };

    //input为传入的窄字符串路径字符串，output为输出的宽字符路径字符串
    bool ToWidePath(const std::string& input, std::wstring& output, DWORD& error)
    {
        if (input.empty() || input.find('\0') != std::string::npos)
        {
            error = ERROR_INVALID_NAME;
            return false;
        }
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            input.data(), static_cast<int>(input.size()), nullptr, 0);
        if (length == 0)
        {
            error = GetLastError();
            return false;
        }
        output.resize(length);
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
                static_cast<int>(input.size()), &output[0], length) == 0)
        {
            error = GetLastError();
            return false;
        }
        return true;
    }

    bool ToUtf8Name(const wchar_t* name, std::string& output, DWORD& error)
    {
        const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            name, -1, nullptr, 0, nullptr, nullptr);
        if (length == 0)
        {
            error = GetLastError();
            return false;
        }
        std::vector<char> buffer(static_cast<size_t>(length));
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, -1,
                buffer.data(), length, nullptr, nullptr) == 0)
        {
            error = GetLastError();
            return false;
        }
        output.assign(buffer.data(), static_cast<size_t>(length - 1));
        return true;
    }

    void AppendJsonString(std::string& output, const std::string& input)
    {
        static const char hex[] = "0123456789ABCDEF";
        output += '"';
        for (unsigned char byte : input)
        {
            if (byte == '"' || byte == '\\')
            {
                output += '\\';
                output += static_cast<char>(byte);
            }
            else if (byte < 0x20)
            {
                output += "\\u00";
                output += hex[byte >> 4];
                output += hex[byte & 0x0F];
            }
            else
            {
                output += static_cast<char>(byte);
            }
        }
        output += '"';
    }
}



int MakeDirectoryInfo()
{
    std::string path;
    if (!CServerSocket::getInstance()->GetFilePath(path))
    {
        return SendDirectoryError(ERROR_INVALID_PARAMETER);
    }

    std::wstring widePath;
    DWORD error = ERROR_SUCCESS;
    if (!ToWidePath(path, widePath, error))
    {
        return SendDirectoryError(error);
    }

    //检查传入的路径是否存在以及是否是目录，W结尾的接口表示传入的字符串是宽字符串，A-窄字符串
    const DWORD attributes = GetFileAttributesW(widePath.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        return SendDirectoryError(GetLastError());
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        return SendDirectoryError(ERROR_DIRECTORY);
    }

    std::wstring pattern = widePath;
    if (pattern.back() != L'\\' && pattern.back() != L'/' &&
        !(pattern.size() == 2 && pattern[1] == L':'))
    {
        pattern += L'\\';
    }
    pattern += L'*';

    WIN32_FIND_DATAW entry{};
    //根据传入的宽字符串来创建搜索句柄，返回到entry中
    HANDLE handle = FindFirstFileW(pattern.c_str(), &entry);
    if (handle == INVALID_HANDLE_VALUE)
    {
        error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND)
        {
            return SendDirectoryPayload("{\"ok\":true,\"entries\":[]}") ? 0 : -1;
        }
        return SendDirectoryError(error);
    }
    //将搜索句柄转交给DirectorySearch，由其管理搜索句柄的生命周期
    DirectorySearch search(handle);

    std::string payload = "{\"ok\":true,\"entries\":[";
    bool first = true;
    while (true)
    {
        //跳过当前目录和上一级目录
        if (wcscmp(entry.cFileName, L".") != 0 &&
            wcscmp(entry.cFileName, L"..") != 0)
        {
            std::string name;
            if (!ToUtf8Name(entry.cFileName, name, error))
            {
                return SendDirectoryError(error);
            }

            if (!first)
            {
                payload += ',';
            }
            payload += "{\"name\":";
            AppendJsonString(payload, name);
            payload += (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
                ? ",\"isDirectory\":true}" : ",\"isDirectory\":false}";
            first = false;

            // Two closing bytes must still fit in one protocol packet.
            if (payload.size() > Cpacket::MaxDataLength - 2)
            {
                return SendDirectoryError(ERROR_MORE_DATA);
            }
        }

        if (!FindNextFileW(handle, &entry))
        {
            error = GetLastError();
            if (error != ERROR_NO_MORE_FILES)
            {
                return SendDirectoryError(error);
            }
            break;
        }
    }
    payload += "]}";
    return SendDirectoryPayload(payload) ? 0 : -1;
}

std::string MakeDriverInfo()
{
    const DWORD drives = GetLogicalDrives();
    if (drives == 0)
    {
        char message[96];
        snprintf(message, sizeof(message), "GetLogicalDrives failed: %lu\n", GetLastError());
        OutputDebugStringA(message);
        return {};
    }

    std::string result;
    for (unsigned int i = 0; i < 26; ++i)
    {
        if ((drives & (1UL << i)) != 0)
        {
            if (!result.empty())
            {
                result += ',';
            }
            result += static_cast<char>('A' + i);
        }
    }

    const Cpacket packet(PacketCommand::ListDrives, reinterpret_cast<const BYTE*>(result.data()), result.size());
    std::vector<BYTE> encoded;
    if (packet.Encode(encoded))
    {
        Dump(encoded.data(), encoded.size());
        if (!CServerSocket::getInstance()->Send(
                reinterpret_cast<const char*>(encoded.data()),
                static_cast<int>(encoded.size())))
        {
            OutputDebugStringA("MakeDriverInfo: packet send failed\n");
        }
    }
    return result;
}

namespace
{
    // The first response is UTF-8 JSON; successful downloads then carry raw
    // file chunks and end with an empty packet. A broken stream closes the socket.
    bool SendFileStatus(PacketCommand command, DWORD error, ULONGLONG size = 0)
    {
        std::string payload;
        if (error != ERROR_SUCCESS)
        {
            payload = "{\"ok\":false,\"error\":" + std::to_string(error) + "}";
        }
        else if (command == PacketCommand::DownLoadFile)
        {
            payload = "{\"ok\":true,\"size\":\"" + std::to_string(size) + "\"}";
        }
        else
        {
            payload = "{\"ok\":true}";
        }
        return CServerSocket::getInstance()->Send(Cpacket(command,
            reinterpret_cast<const BYTE*>(payload.data()), payload.size()));
    }

    class FileHandle
    {
    public:
        explicit FileHandle(HANDLE handle) : m_handle(handle) {}
        ~FileHandle() { if (m_handle != INVALID_HANDLE_VALUE) CloseHandle(m_handle); }
        FileHandle(const FileHandle&) = delete;
        FileHandle& operator=(const FileHandle&) = delete;
        HANDLE get() const { return m_handle; }
    private:
        HANDLE m_handle;
    };

    bool GetWideFilePath(std::wstring& path, DWORD& error)
    {
        std::string utf8Path;
        if (!CServerSocket::getInstance()->GetFilePath(utf8Path))
        {
            error = ERROR_INVALID_PARAMETER;
            return false;
        }
        return ToWidePath(utf8Path, path, error);
    }
}

int OpenFile()
{
    std::wstring path;
    DWORD error = ERROR_SUCCESS;
    if (!GetWideFilePath(path, error))
    {
        return SendFileStatus(PacketCommand::OpenFile, error) ? 0 : -1;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        error = GetLastError();
    }
    else if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    {
        error = ERROR_DIRECTORY;
    }
    else
    {
        SHELLEXECUTEINFOW info{};
        info.cbSize = sizeof(info);
        info.fMask = SEE_MASK_FLAG_NO_UI;
        info.lpVerb = L"open";
        info.lpFile = path.c_str();
        info.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&info))
        {
            error = GetLastError();
            if (error == ERROR_SUCCESS) error = ERROR_GEN_FAILURE;
        }
    }
    return SendFileStatus(PacketCommand::OpenFile, error) ? 0 : -1;
}

int DownloadFile()
{
    std::wstring path;
    DWORD error = ERROR_SUCCESS;
    if (!GetWideFilePath(path, error))
    {
        return SendFileStatus(PacketCommand::DownLoadFile, error) ? 0 : -1;
    }
    FileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE)
    {
        return SendFileStatus(PacketCommand::DownLoadFile, GetLastError()) ? 0 : -1;
    }
    if (GetFileType(file.get()) != FILE_TYPE_DISK)
    {
        return SendFileStatus(PacketCommand::DownLoadFile, ERROR_INVALID_PARAMETER) ? 0 : -1;
    }
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(file.get(), &fileSize))
    {
        return SendFileStatus(PacketCommand::DownLoadFile, GetLastError()) ? 0 : -1;
    }
    ULONGLONG remaining = static_cast<ULONGLONG>(fileSize.QuadPart);
    if (!SendFileStatus(PacketCommand::DownLoadFile, ERROR_SUCCESS, remaining))
    {
        return -1;
    }
    BYTE buffer[64 * 1024];
    while (remaining != 0)
    {
        const DWORD requested = static_cast<DWORD>(
            remaining < sizeof(buffer) ? remaining : sizeof(buffer));
        DWORD received = 0;
        if (!ReadFile(file.get(), buffer, requested, &received, nullptr) || received == 0)
        {
            return -1;
        }
        if (!CServerSocket::getInstance()->Send(
            Cpacket(PacketCommand::DownLoadFile, buffer, received)))
        {
            return -1;
        }
        remaining -= received;
    }
    return CServerSocket::getInstance()->Send(
        Cpacket(PacketCommand::DownLoadFile, nullptr, 0)) ? 0 : -1;
}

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

int main()
{
    int nRetCode = 0;

    HMODULE hModule = ::GetModuleHandle(nullptr);

    if (hModule != nullptr)
    {
        // 初始化 MFC 并在失败时显示错误
        if (!AfxWinInit(hModule, nullptr, ::GetCommandLine(), 0))
        {
            // TODO: 在此处为应用程序的行为编写代码。
            wprintf(L"错误: MFC 初始化失败\n");
            nRetCode = 1;
        }
        else
        {
            //通过这种方式创建的ServerSocket全局唯一
            CServerSocket* server = CServerSocket::getInstance();
            int count = 0;
            if (!server->InitSocket())
            {
                MessageBox(NULL, _T("网络初始化异常，请检查网络状态"), _T("网络初始化失败"), MB_OK | MB_ICONERROR);
                exit(0);
            }
            while (true)
            {
                if (!server->AcceptClient())
                {
                    count++;
                    if (count >= 3)
                    {
                        MessageBox(NULL, _T("多次无法正常接入用户，结束程序"),
                            _T("接入用户失败"), MB_OK | MB_ICONERROR);
                        return 1;
                    }

                    fprintf(stderr, "Accept failed, retry: %d\n", count);
                    continue;
                }

                count = 0;
                server->DealCommand();
                server->CloseClient();
            }
        }
    }
    else
    {
        // TODO: 更改错误代码以符合需要
        wprintf(L"错误: GetModuleHandle 失败\n");
        nRetCode = 1;
    }

    return nRetCode;
}

// RemoteControl.cpp : 此文件包含 "main" 函数。程序执行将在此处开始并结束。
//

#include "pch.h"
#include "framework.h"
#include "RemoteControl.h"
#include "ServerSocket.h"
#include <direct.h>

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
    DirectorySearch search(handle);

    std::string payload = "{\"ok\":true,\"entries\":[";
    bool first = true;
    while (true)
    {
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

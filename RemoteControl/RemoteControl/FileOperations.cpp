#include "pch.h"
#include "FileOperations.h"
#include "FileUtils.h"
#include "ServerSocket.h"
#include <shellapi.h>

namespace
{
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
    if (!FileUtils::ToWidePath(path, widePath, error))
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
            if (!FileUtils::ToUtf8Name(entry.cFileName, name, error))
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
        return FileUtils::ToWidePath(utf8Path, path, error);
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

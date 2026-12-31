#include "pch.h"
#include "FileUtils.h"
#include <vector>

namespace FileUtils
{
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
}

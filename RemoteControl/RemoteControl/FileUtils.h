#pragma once

#include "framework.h"
#include <string>

namespace FileUtils
{
    bool ToWidePath(const std::string& input, std::wstring& output, DWORD& error);
    bool ToUtf8Name(const wchar_t* name, std::string& output, DWORD& error);
}

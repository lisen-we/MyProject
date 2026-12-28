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

    const Cpacket packet(1, reinterpret_cast<const BYTE*>(result.data()), result.size());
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

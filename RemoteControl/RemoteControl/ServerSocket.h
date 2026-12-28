#pragma once
#include "framework.h"

// 单线程 TCP 回显服务器，每次处理一个客户端。
class CServerSocket
{
public:
    static CServerSocket* getInstance();

    bool InitSocket(unsigned short port = 9527);
    bool AcceptClient();
    void DealCommand();
    bool Send(const char* pData, int nSize);
    void CloseClient();
    void CloseServer();

private:
    CServerSocket();
    ~CServerSocket();
    CServerSocket(const CServerSocket&) = delete;
    CServerSocket& operator=(const CServerSocket&) = delete;

    static void releaseInstance();
    static CServerSocket* m_instance;

    // 静态辅助对象在 main 前创建单例，在程序正常退出时释放它。
    class CHelper
    {
    public:
        CHelper() { CServerSocket::getInstance(); }
        ~CHelper() { CServerSocket::releaseInstance(); }
    };
    static CHelper m_helper;

    int m_startupError;
    SOCKET m_serverSocket = INVALID_SOCKET;
    SOCKET m_clientSocket = INVALID_SOCKET;
};

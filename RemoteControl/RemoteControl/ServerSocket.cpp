#include "pch.h"
#include "ServerSocket.h"

CServerSocket* CServerSocket::m_instance = nullptr;
CServerSocket::CHelper CServerSocket::m_helper;

CServerSocket* CServerSocket::getInstance()
{
    if (m_instance == nullptr)
    {
        m_instance = new CServerSocket();
    }
    return m_instance;
}

void CServerSocket::releaseInstance()
{
    CServerSocket* instance = m_instance;
    m_instance = nullptr;
    delete instance;
}

CServerSocket::CServerSocket()
{
    m_clientSocket = INVALID_SOCKET;
    WSADATA data{};
    m_startupError = WSAStartup(MAKEWORD(1, 1), &data);
}

CServerSocket::~CServerSocket()
{
    CloseServer();
    if (m_startupError == 0)
    {
        WSACleanup();
    }
}

bool CServerSocket::InitSocket(unsigned short port)
{
    if (m_startupError != 0)
    {
        fprintf(stderr, "WSAStartup failed: %d\n", m_startupError);
        return false;
    }

    CloseServer();
    m_serverSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_serverSocket == INVALID_SOCKET)
    {
        fprintf(stderr, "socket failed: %d\n", WSAGetLastError());
        return false;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(port);
    if (bind(m_serverSocket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR)
    {
        fprintf(stderr, "bind failed on port %hu: %d\n", port, WSAGetLastError());
        CloseServer();
        return false;
    }

    if (listen(m_serverSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        fprintf(stderr, "listen failed: %d\n", WSAGetLastError());
        CloseServer();
        return false;
    }

    printf("Listening on 0.0.0.0:%hu\n", port);
    return true;
}

bool CServerSocket::AcceptClient()
{
    while (true)
    {
        sockaddr_in client_addr;
        int client_addr_size = sizeof(client_addr);
        m_clientSocket = accept(m_serverSocket, (sockaddr*)&client_addr, &client_addr_size);
        if (m_clientSocket != INVALID_SOCKET)
        {
            return true;
        }

        const int error = WSAGetLastError();
        // A pending connection can be reset before accept completes.
        if (error != WSAECONNRESET)
        {
            fprintf(stderr, "accept failed: %d\n", error);
            return false;
        }
    }
}

void CServerSocket::DealCommand()
{
    char buffer[1024];
    while (true)
    {
        const int received = recv(m_clientSocket, buffer, sizeof(buffer), 0);
        if (received == 0)
        {
            return;
        }
        if (received == SOCKET_ERROR)
        {
            fprintf(stderr, "recv failed: %d\n", WSAGetLastError());
            return;
        }

        // send may consume only part of the received data.
        int sent = 0;
        while (sent < received)
        {
            const int count = send(m_clientSocket, buffer + sent, received - sent, 0);
            if (count == SOCKET_ERROR)
            {
                fprintf(stderr, "send failed: %d\n", WSAGetLastError());
                return;
            }
            if (count == 0)
            {
                return;
            }
            sent += count;
        }
    }
}
bool CServerSocket::Send(const char* pData, int nSize)
{
    if (m_clientSocket == -1) return false;
    return send(m_clientSocket, pData, nSize, 0) > 0;
}
void CServerSocket::CloseClient()
{
    if (m_clientSocket != INVALID_SOCKET)
    {
        closesocket(m_clientSocket);
        m_clientSocket = INVALID_SOCKET;
    }
}

void CServerSocket::CloseServer()
{
    CloseClient();
    if (m_serverSocket != INVALID_SOCKET)
    {
        closesocket(m_serverSocket);
        m_serverSocket = INVALID_SOCKET;
    }
}

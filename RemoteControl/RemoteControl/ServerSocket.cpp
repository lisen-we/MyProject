#include "pch.h"
#include "ServerSocket.h"

namespace
{
    constexpr size_t PacketPrefixSize = 8;
    constexpr size_t PacketChecksumSize = 2;
    constexpr size_t PacketOverhead = PacketPrefixSize + PacketChecksumSize;

    void WritePacketWord(std::vector<BYTE>& output, WORD value)
    {
        output.push_back(static_cast<BYTE>(value >> 8));
        output.push_back(static_cast<BYTE>(value));
    }

    void WritePacketDword(std::vector<BYTE>& output, DWORD value)
    {
        output.push_back(static_cast<BYTE>(value >> 24));
        output.push_back(static_cast<BYTE>(value >> 16));
        output.push_back(static_cast<BYTE>(value >> 8));
        output.push_back(static_cast<BYTE>(value));
    }

    WORD ReadPacketWord(const BYTE* data)
    {
        return static_cast<WORD>((static_cast<WORD>(data[0]) << 8) | data[1]);
    }

    DWORD ReadPacketDword(const BYTE* data)
    {
        return (static_cast<DWORD>(data[0]) << 24) |
            (static_cast<DWORD>(data[1]) << 16) |
            (static_cast<DWORD>(data[2]) << 8) |
            static_cast<DWORD>(data[3]);
    }

    WORD PacketChecksum(const BYTE* data, size_t size)
    {
        unsigned long sum = 0;
        for (size_t i = 0; i < size; ++i)
        {
            sum += data[i];
        }
        return static_cast<WORD>(sum & 0xFFFF);
    }
}

bool Cpacket::Encode(std::vector<BYTE>& output) const
{
    if (strData.size() > MaxDataLength)
    {
        return false;
    }

    output.clear();
    output.reserve(PacketOverhead + strData.size());
    WritePacketWord(output, Head);
    WritePacketDword(output, static_cast<DWORD>(strData.size()));
    WritePacketWord(output, sCmd);
    for (unsigned char byte : strData)
    {
        output.push_back(static_cast<BYTE>(byte));
    }
    WritePacketWord(output, PacketChecksum(output.data(), output.size()));
    return true;
}

Cpacket::ParseResult Cpacket::TryDecode(const BYTE* data, size_t size,
    Cpacket& packet, size_t& consumed)
{
    consumed = 0;
    if (size == 0)
    {
        return ParseResult::Incomplete;
    }
    if (data == nullptr)
    {
        return ParseResult::Invalid;
    }
    if (size < 2)
    {
        return ParseResult::Incomplete;
    }
    if (ReadPacketWord(data) != Head)
    {
        return ParseResult::Invalid;
    }
    if (size < PacketPrefixSize)
    {
        return ParseResult::Incomplete;
    }

    const DWORD dataLength = ReadPacketDword(data + 2);
    if (dataLength > MaxDataLength)
    {
        return ParseResult::Invalid;
    }
    const size_t packetSize = PacketOverhead + static_cast<size_t>(dataLength);
    if (size < packetSize)
    {
        return ParseResult::Incomplete;
    }

    const WORD expectedSum = ReadPacketWord(data + packetSize - PacketChecksumSize);
    if (PacketChecksum(data, packetSize - PacketChecksumSize) != expectedSum)
    {
        return ParseResult::Invalid;
    }

    packet.sHead = Head;
    packet.nLength = dataLength;
    packet.sCmd = ReadPacketWord(data + 6);
    packet.strData.assign(reinterpret_cast<const char*>(data + PacketPrefixSize), dataLength);
    packet.sSum = expectedSum;
    consumed = packetSize;
    return ParseResult::Complete;
}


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
    BYTE buffer[4096];
    std::vector<BYTE> pending;

    while (true)
    {
        const int received = recv(m_clientSocket, reinterpret_cast<char*>(buffer),
            sizeof(buffer), 0);
        if (received == 0)
        {
            if (!pending.empty())
            {
                fprintf(stderr, "Client closed with an incomplete packet.\n");
            }
            return;
        }
        if (received == SOCKET_ERROR)
        {
            fprintf(stderr, "recv failed: %d\n", WSAGetLastError());
            return;
        }

        pending.insert(pending.end(), buffer, buffer + received);
        size_t offset = 0;
        while (offset < pending.size())
        {
            Cpacket packet;
            size_t consumed = 0;
            const Cpacket::ParseResult result = Cpacket::TryDecode(
                pending.data() + offset, pending.size() - offset, packet, consumed);
            if (result == Cpacket::ParseResult::Incomplete)
            {
                break;
            }
            if (result == Cpacket::ParseResult::Invalid)
            {
                fprintf(stderr, "Invalid packet. Closing client connection.\n");
                return;
            }

            std::vector<BYTE> response;
            if (!packet.Encode(response))
            {
                fprintf(stderr, "Failed to encode response packet.\n");
                return;
            }
            size_t sent = 0;
            while (sent < response.size())
            {
                const int count = send(m_clientSocket,
                    reinterpret_cast<const char*>(response.data() + sent),
                    static_cast<int>(response.size() - sent), 0);
                if (count == SOCKET_ERROR)
                {
                    fprintf(stderr, "send failed: %d\n", WSAGetLastError());
                    return;
                }
                if (count == 0)
                {
                    return;
                }
                sent += static_cast<size_t>(count);
            }
            offset += consumed;
        }

        if (offset != 0)
        {
            pending.erase(pending.begin(), pending.begin() + offset);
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

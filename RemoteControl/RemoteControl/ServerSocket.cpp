#include "pch.h"
#include "ServerSocket.h"
#include "FileOperations.h"
#include "MouseOperations.h"
#include "ScreenOperations.h"
#include <stdexcept>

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

    void WritePacketPrefix(BYTE* output, DWORD length, WORD command)
    {
        output[0] = static_cast<BYTE>(Cpacket::Head >> 8);
        output[1] = static_cast<BYTE>(Cpacket::Head);
        output[2] = static_cast<BYTE>(length >> 24);
        output[3] = static_cast<BYTE>(length >> 16);
        output[4] = static_cast<BYTE>(length >> 8);
        output[5] = static_cast<BYTE>(length);
        output[6] = static_cast<BYTE>(command >> 8);
        output[7] = static_cast<BYTE>(command);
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

    LONG ReadPacketCoordinate(const BYTE* data)
    {
        const DWORD raw = ReadPacketDword(data);
        LONGLONG value = static_cast<LONGLONG>(raw);
        if ((raw & 0x80000000UL) != 0)
        {
            value -= 0x100000000LL;
        }
        return static_cast<LONG>(value);
    }

    WORD PacketChecksum(const BYTE* data, size_t size, WORD initial = 0)
    {
        unsigned long sum = initial;
        for (size_t i = 0; i < size; ++i)
        {
            sum += data[i];
        }
        return static_cast<WORD>(sum & 0xFFFF);
    }
}

Cpacket::Cpacket(PacketCommand command, const BYTE* data, size_t size)
    : sHead(Head), nLength(0), sCmd(command), sSum(0)
{
    if (size > MaxDataLength)
    {
        throw std::length_error("Packet data exceeds the maximum length");
    }
    if (data == nullptr && size != 0)
    {
        throw std::invalid_argument("Packet data is null");
    }

    if (size != 0)
    {
        strData.assign(reinterpret_cast<const char*>(data), size);
    }
    nLength = static_cast<DWORD>(size);

    BYTE prefix[PacketPrefixSize];
    WritePacketPrefix(prefix, nLength, CommandValue(sCmd));
    const WORD prefixSum = PacketChecksum(prefix, sizeof(prefix));
    sSum = PacketChecksum(reinterpret_cast<const BYTE*>(strData.data()),
        strData.size(), prefixSum);
}

bool Cpacket::Encode(std::vector<BYTE>& output) const
{
    if (strData.size() > MaxDataLength)
    {
        return false;
    }

    output.clear();
    output.reserve(PacketOverhead + strData.size());
    output.resize(PacketPrefixSize);
    WritePacketPrefix(output.data(), static_cast<DWORD>(strData.size()), CommandValue(sCmd));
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
    packet.sCmd = static_cast<PacketCommand>(ReadPacketWord(data + 6));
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
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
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

    printf("Listening on 127.0.0.1:%hu\n", port);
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
            m_packet = Cpacket();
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

            // Process each complete command while its client is still connected.
            m_packet = packet;
            if (packet.sCmd == PacketCommand::ListDrives)
            {
                MakeDriverInfo();
            }
            else if (packet.sCmd == PacketCommand::ListDirectory)
            {
                if (MakeDirectoryInfo() != 0)
                {
                    return;
                }
            }
            else if (packet.sCmd == PacketCommand::OpenFile)
            {
                if (OpenFile() != 0)
                {
                    return;
                }
            }
            else if (packet.sCmd == PacketCommand::DownLoadFile)
            {
                if (DownloadFile() != 0)
                {
                    return;
                }
            }
            else if (packet.sCmd == PacketCommand::MouseEvent)
            {
                if (MouseEvent() != 0)
                {
                    return;
                }
            }
            else if (packet.sCmd == PacketCommand::ScreenCapture)
            {
                if (SendScreen(packet) != 0)
                {
                    return;
                }
            }
            else if (!Send(packet))
            {
                return;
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
    if (m_clientSocket == INVALID_SOCKET || nSize < 0 ||
        (pData == nullptr && nSize != 0))
    {
        return false;
    }

    int sent = 0;
    while (sent < nSize)
    {
        const int count = send(m_clientSocket, pData + sent, nSize - sent, 0);
        if (count == SOCKET_ERROR)
        {
            fprintf(stderr, "send failed: %d\n", WSAGetLastError());
            return false;
        }
        if (count == 0)
        {
            return false;
        }
        sent += count;
    }
    return true;
}

bool CServerSocket::Send(const Cpacket& pack)
{
    std::vector<BYTE> encoded;
    if (!pack.Encode(encoded))
    {
        return false;
    }
    return Send(reinterpret_cast<const char*>(encoded.data()),
        static_cast<int>(encoded.size()));
}
PacketCommand CServerSocket::GetPackCmd()
{
    //返回经过DealCommand处理之后pack中保存的命令信息
    return m_packet.sCmd;
}
bool CServerSocket::GetFilePath(std::string& strPath)
{
    if (m_packet.sCmd == PacketCommand::ListDirectory ||
        m_packet.sCmd == PacketCommand::OpenFile ||
        m_packet.sCmd == PacketCommand::DownLoadFile)
    {
        strPath = m_packet.strData;
        return true;
    }
    return false;
}
bool CServerSocket::GetMouseEvent(MOUSE& mouse) const
{
    constexpr size_t MousePayloadSize = 12;
    if (m_packet.sCmd != PacketCommand::MouseEvent ||
        m_packet.strData.size() != MousePayloadSize)
    {
        return false;
    }

    const BYTE* data = reinterpret_cast<const BYTE*>(m_packet.strData.data());
    const WORD action = ReadPacketWord(data);
    const WORD button = ReadPacketWord(data + 2);
    if (action > static_cast<WORD>(MouseAction::Move) ||
        (button != static_cast<WORD>(MouseButton::Left) &&
         button != static_cast<WORD>(MouseButton::Right) &&
         button != static_cast<WORD>(MouseButton::Middle) &&
         button != static_cast<WORD>(MouseButton::None)))
    {
        return false;
    }

    const MouseAction parsedAction = static_cast<MouseAction>(action);
    const MouseButton parsedButton = static_cast<MouseButton>(button);
    if ((parsedAction == MouseAction::Move) != (parsedButton == MouseButton::None))
    {
        return false;
    }

    mouse.mouseAction = parsedAction;
    mouse.mouseButton = parsedButton;
    mouse.ptXY.x = ReadPacketCoordinate(data + 4);
    mouse.ptXY.y = ReadPacketCoordinate(data + 8);
    return true;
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

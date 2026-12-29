#pragma once
#include "framework.h"
#include <string>
#include <vector>

enum class PacketCommand : WORD
{
    None = 0,
    ListDrives = 1, //枚举磁盘
    ListDirectory = 2,  //枚举文件夹
    OpenFile = 3, //打开文件
    DownLoadFile = 4 //下载文件
};

constexpr WORD CommandValue(PacketCommand command) noexcept
{
    return static_cast<WORD>(command);
}

// 发送的数据包定义
class Cpacket
{
public:
    //枚举解析结果
    enum class ParseResult
    {
        Complete,
        Incomplete,
        Invalid
    };

    static constexpr WORD Head = 0xFFFE;
    static constexpr DWORD MaxDataLength = 1024 * 1024;

    Cpacket() : sHead(Head), nLength(0), sCmd(PacketCommand::None), sSum(0) {}
    Cpacket(PacketCommand command, const BYTE* data, size_t size);
    Cpacket(const Cpacket& packet) = default;
    Cpacket& operator=(const Cpacket& pack) = default;
    //将当前的数据包转换成可以使用TCP发送的字节流
    bool Encode(std::vector<BYTE>& output) const;
    static ParseResult TryDecode(const BYTE* data, size_t size,
        Cpacket& packet, size_t& consumed);

    WORD sHead;
    DWORD nLength;
    PacketCommand sCmd; // 控制命令
    std::string strData;
    WORD sSum; // 和校验
};
// 单线程 TCP 回显服务器，每次处理一个客户端。
class CServerSocket
{
public:
    static CServerSocket* getInstance();

    bool InitSocket(unsigned short port = 9527);
    bool AcceptClient();
    void DealCommand();
    bool Send(const char* pData, int nSize);
    bool Send(const Cpacket& pack);
    PacketCommand GetPackCmd();
    bool GetFilePath(std::string& strPath);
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
    Cpacket m_packet;
    SOCKET m_serverSocket = INVALID_SOCKET;
    SOCKET m_clientSocket = INVALID_SOCKET;
};

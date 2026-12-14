#include "SendServerMessage.h"
#include "HandleClientMessage.h"
#include <sys/epoll.h>
#include <arpa/inet.h>
#include <errno.h>
#include <sys/socket.h>
#include <cstdio>
#include <vector>
#include <cstdint>
namespace
{
    // 限制每个慢客户端积压的数据量，防止无限增长。
    constexpr std::size_t MaxPendingSendBytes = 4u * 1024u * 1024u;

    void Put16(std::vector<unsigned char>& bytes, std::uint16_t value)
    {
        bytes.push_back(static_cast<unsigned char>(value >> 8));
        bytes.push_back(static_cast<unsigned char>(value));
    }

    void Put32(std::vector<unsigned char>& bytes, std::uint32_t value)
    {
        for (int shift = 24; shift >= 0; shift -= 8)
            bytes.push_back(static_cast<unsigned char>(value >> shift));
    }

    void Put64(std::vector<unsigned char>& bytes, std::uint64_t value)
    {
        for (int shift = 56; shift >= 0; shift -= 8)
            bytes.push_back(static_cast<unsigned char>(value >> shift));
    }

    void PutHeader(std::vector<unsigned char>& frame, std::uint32_t bodySize, ClientCommandType type)
    {
        Put32(frame, bodySize);
        Put16(frame, ClientProtocolVersion);
        frame.push_back(static_cast<std::uint8_t>(type));
    }

    bool BuildFileTransferResult(std::vector<unsigned char>& frame, ClientCommandType type,
        bool succeeded, const FileTransferResult& result)
    {
        if (result.errorMessage.size() > 65535) return false;
        PutHeader(frame, static_cast<std::uint32_t>(27 + result.errorMessage.size()), type);
        frame.push_back(succeeded ? 1 : 0);
        Put64(frame, result.fileId);
        Put64(frame, result.transferId);
        Put64(frame, result.nextOffset);
        Put16(frame, static_cast<std::uint16_t>(result.errorMessage.size()));
        frame.insert(frame.end(), result.errorMessage.begin(), result.errorMessage.end());
        return true;
    }

    bool PrepareNextDownloadFrame(int clientFd, std::string& buffer)
    {
        ParsedClientMessage parsed;
        parsed.header.type = ClientCommandType::FileDownloadChunk;
        FileTransferResult result;
        bool succeeded = HandleFileDownLoadRequest(clientFd, FileDownloadOperation::Chunk, parsed, result);
        std::vector<unsigned char> frame;
        if (succeeded && !result.data.empty())
        {
            PutHeader(frame, static_cast<std::uint32_t>(16 + result.data.size()),
                ClientCommandType::FileDownloadChunk);
            Put64(frame, result.transferId);
            Put64(frame, result.offset);
            frame.insert(frame.end(), result.data.begin(), result.data.end());
        }
        else
        {
            if (succeeded)
            {
                parsed.header.type = ClientCommandType::FileDownloadComplete;
                succeeded = HandleFileDownLoadRequest(clientFd, FileDownloadOperation::Complete, parsed, result);
            }
            if (!BuildFileTransferResult(frame, ClientCommandType::FileDownloadComplete, succeeded, result))
                return false;
        }
        buffer.assign(reinterpret_cast<const char*>(frame.data()), frame.size());
        return true;
    }

    bool QueueClientFrame(int clientFd, int epollFd, const char* data, std::size_t size)
    {
        auto it = sessions.find(clientFd);
        if (it == sessions.end()) return false;
        clientSession& session = it->second;
        //pending 表示的是缓冲区中剩余的需要发送的字节数量
        const std::size_t pending = session.sendBuffer.size() - session.sendOffset;
        //当前的函数执行逻辑是将size字节的数据追加到发送缓冲区中，所以当追加的数据大于
        //最大的剩余空间的时候返回错误
        if (size > MaxPendingSendBytes - pending) return false;
        if (session.sendOffset != 0)
        {
            session.sendBuffer.erase(0, session.sendOffset);
            session.sendOffset = 0;
        }
        //将data追加到sendBuffer后
        session.sendBuffer.append(data, size);
        return FlushClientSendBuffer(clientFd, epollFd);
    }
}

bool FlushClientSendBuffer(int clientFd, int epollFd)
{
    auto it = sessions.find(clientFd);
    if (it == sessions.end()) return false;
    clientSession& session = it->second;
    while (session.sendOffset < session.sendBuffer.size())
    {
        //从offset往后开始发送数据
        const ssize_t count = send(clientFd, session.sendBuffer.data() + session.sendOffset,
            session.sendBuffer.size() - session.sendOffset, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count > 0)
            session.sendOffset += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR)
            continue;
        //如果暂时无法发送数据也退出循环
        else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        else
            return false;
    }
    // 发送缓冲区中是否还有未发送数据
    bool pending = session.sendOffset < session.sendBuffer.size();
    if (!pending)
    {
        session.sendBuffer.clear();
        session.sendOffset = 0;
        // 每轮最多准备一个分块，避免整份文件占满队列或长期占用事件循环。
        if (session.download)
        {
            if (!PrepareNextDownloadFrame(clientFd, session.sendBuffer)) return false;
            pending = true;
        }
    }
    epoll_event event{};
    event.data.fd = clientFd;
    //这里的作用是更新epfd监听客户端套接字的事件
    //如果存在未发送完成的数据就更新监听事件为EPOLLOUT
    //如果发送完成了就继续监听socket的EPOLLIN
    event.events = EPOLLIN | (pending ? EPOLLOUT : 0);
    return epoll_ctl(epollFd, EPOLL_CTL_MOD, clientFd, &event) == 0;
}

// 群聊通知正文：房间 ID、账号长度、账号、昵称长度、昵称、文本长度、文本。
bool SendGroupChatMessage(int clientFd, int epollFd, std::uint32_t roomId,
    const std::string& account, const std::string& nickname, const std::string& text)
{
    const std::uint32_t bodyLength = static_cast<std::uint32_t>(
        4 + 2 + account.size() + 2 + nickname.size() + 4 + text.size());
    const std::uint8_t type = static_cast<std::uint8_t>(ClientCommandType::GroupChatRequest);
    const std::uint16_t accountLength = static_cast<std::uint16_t>(account.size());
    const std::uint16_t nicknameLength = static_cast<std::uint16_t>(nickname.size());
    const std::uint32_t textLength = static_cast<std::uint32_t>(text.size());

    // 消息头、房间 ID 和账号长度均以大端序写入。
    const unsigned char prefix[] = {
        static_cast<unsigned char>(bodyLength >> 24),
        static_cast<unsigned char>(bodyLength >> 16),
        static_cast<unsigned char>(bodyLength >> 8),
        static_cast<unsigned char>(bodyLength & 0xff),
        static_cast<unsigned char>(ClientProtocolVersion >> 8),
        static_cast<unsigned char>(ClientProtocolVersion & 0xff),
        type,
        static_cast<unsigned char>(roomId >> 24),
        static_cast<unsigned char>(roomId >> 16),
        static_cast<unsigned char>(roomId >> 8),
        static_cast<unsigned char>(roomId & 0xff),
        static_cast<unsigned char>(accountLength >> 8),
        static_cast<unsigned char>(accountLength & 0xff)
    };
    const unsigned char nicknameLengthBytes[] = {
        static_cast<unsigned char>(nicknameLength >> 8),
        static_cast<unsigned char>(nicknameLength & 0xff)
    };
    const unsigned char textLengthBytes[] = {
        static_cast<unsigned char>(textLength >> 24),
        static_cast<unsigned char>(textLength >> 16),
        static_cast<unsigned char>(textLength >> 8),
        static_cast<unsigned char>(textLength & 0xff)
    };

    std::vector<unsigned char> frame;
    frame.reserve(ClientMessageHeaderSize + bodyLength);
    frame.insert(frame.end(), prefix, prefix + sizeof(prefix));
    frame.insert(frame.end(), account.begin(), account.end());
    frame.insert(frame.end(), nicknameLengthBytes, nicknameLengthBytes + sizeof(nicknameLengthBytes));
    frame.insert(frame.end(), nickname.begin(), nickname.end());
    frame.insert(frame.end(), textLengthBytes, textLengthBytes + sizeof(textLengthBytes));
    frame.insert(frame.end(), text.begin(), text.end());
    return QueueClientFrame(clientFd, epollFd,
        reinterpret_cast<const char*>(frame.data()), frame.size());
}

bool SendCreateUserResponse(int clientFd, int epollFd, bool registered)
{
    const std::uint8_t type = static_cast<std::uint8_t>(ClientCommandType::CreateUserRequest);
    const unsigned char frame[] = {
        0, 0, 0, 1,  // 正文长度
        static_cast<unsigned char>(ClientProtocolVersion >> 8),
        static_cast<unsigned char>(ClientProtocolVersion & 0xff),
        type,  // 注册响应类型
        static_cast<unsigned char>(registered ? 1 : 0)
    };
    return QueueClientFrame(clientFd, epollFd,
        reinterpret_cast<const char*>(frame), sizeof(frame));
}
bool SendUserLoginResponse(int clientFd, int epollFd, bool loggedIn)
{
    // 消息头：正文长度 1、协议版本和登录响应类型。
    const std::uint8_t type = static_cast<std::uint8_t>(ClientCommandType::LoginRequest);
    const unsigned char frame[] = {0, 0, 0, 1,
        static_cast<unsigned char>(ClientProtocolVersion >> 8),
        static_cast<unsigned char>(ClientProtocolVersion & 0xff),
        type,
        static_cast<unsigned char>(loggedIn ? 1 : 0)};
    return QueueClientFrame(clientFd, epollFd,
        reinterpret_cast<const char*>(frame), sizeof(frame));
}

bool SendSelfInformationResponse(int clientFd, int epollFd, bool succeeded, const UserProfile& profile)
{
    std::vector<unsigned char> frame;
    auto put16 = [&](std::uint16_t n) { frame.push_back(n >> 8); frame.push_back(n & 0xff); };
    auto put32 = [&](std::uint32_t n) {
        frame.push_back(n >> 24); frame.push_back((n >> 16) & 0xff);
        frame.push_back((n >> 8) & 0xff); frame.push_back(n & 0xff);
    };
    const std::uint32_t bodySize = succeeded
        ? static_cast<std::uint32_t>(1 + 4 + 2 + profile.account.size() + 2 + profile.nickname.size())
        : 1;
    put32(bodySize);
    put16(ClientProtocolVersion);
    frame.push_back(static_cast<std::uint8_t>(ClientCommandType::SelfInformationRequest));
    frame.push_back(succeeded ? 1 : 0);
    if (succeeded)
    {
        put32(profile.roomId);
        put16(static_cast<std::uint16_t>(profile.account.size()));
        frame.insert(frame.end(), profile.account.begin(), profile.account.end());
        put16(static_cast<std::uint16_t>(profile.nickname.size()));
        frame.insert(frame.end(), profile.nickname.begin(), profile.nickname.end());
    }
    return QueueClientFrame(clientFd, epollFd,
        reinterpret_cast<const char*>(frame.data()), frame.size());
}

// 上传结果正文：结果、文件 ID、传输 ID、下一偏移、错误信息长度和 UTF-8 错误信息。
bool SendFileTransferResult(int clientFd, int epollFd, ClientCommandType type,
    bool succeeded, const FileTransferResult& result)
{
    std::vector<unsigned char> frame;
    if (!BuildFileTransferResult(frame, type, succeeded, result)) return false;
    return QueueClientFrame(clientFd, epollFd,
        reinterpret_cast<const char*>(frame.data()), frame.size());
}

bool SendFileDownloadResponse(int clientFd, int epollFd, bool succeeded,
    const FileTransferResult& result)
{
    if (result.fileName.size() > 255 || result.errorMessage.size() > 65535) return false;
    std::vector<unsigned char> frame;
    PutHeader(frame, static_cast<std::uint32_t>(37 + result.fileName.size() + result.errorMessage.size()),
        ClientCommandType::FileDownloadRequest);
    frame.push_back(succeeded ? 1 : 0);
    Put64(frame, result.fileId);
    Put64(frame, result.transferId);
    Put64(frame, result.fileSize);
    Put64(frame, result.nextOffset);
    Put16(frame, static_cast<std::uint16_t>(result.fileName.size()));
    frame.insert(frame.end(), result.fileName.begin(), result.fileName.end());
    Put16(frame, static_cast<std::uint16_t>(result.errorMessage.size()));
    frame.insert(frame.end(), result.errorMessage.begin(), result.errorMessage.end());
    return QueueClientFrame(clientFd, epollFd,
        reinterpret_cast<const char*>(frame.data()), frame.size());
}

bool SendStreamUploadResponse(int clientFd, int epollFd, bool succeeded, const FileTransferResult& result,
    std::uint16_t port, const std::array<unsigned char, 16>& token)
{
    if (result.errorMessage.size() > 65535) return false;
    std::vector<unsigned char> frame;
    PutHeader(frame, static_cast<std::uint32_t>(37 + result.errorMessage.size()), ClientCommandType::StreamUploadRequest);
    frame.push_back(succeeded ? 1 : 0);
    Put64(frame, result.fileId);
    Put64(frame, result.transferId);
    Put16(frame, port);
    frame.insert(frame.end(), token.begin(), token.end());
    Put16(frame, static_cast<std::uint16_t>(result.errorMessage.size()));
    frame.insert(frame.end(), result.errorMessage.begin(), result.errorMessage.end());
    return QueueClientFrame(clientFd, epollFd, reinterpret_cast<const char*>(frame.data()), frame.size());
}

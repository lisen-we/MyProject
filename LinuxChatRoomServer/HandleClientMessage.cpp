#include "HandleClientMessage.h"
#include "SendServerMessage.h"
#include <sys/epoll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <cstring>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <memory>
#include <cerrno>
#include <limits>
#include <fcntl.h>
#include <sys/stat.h>
#include <hiredis/hiredis.h>
#include <sodium.h>

std::unordered_map<int, clientSession> sessions;

struct FileDownloadTask
{
    int fd = -1;
    std::uint64_t fileId = 0;
    std::uint64_t transferId = 0;
    std::uint64_t fileSize = 0;
    std::uint64_t nextOffset = 0;
    std::uint32_t roomId = 0;
    std::string account;
    std::string fileName;

    ~FileDownloadTask()
    {
        if (fd >= 0) close(fd);
    }
};

bool AppendClientMessage(int client_fd,char* message,int size)
{
	if (message == nullptr || size <= 0)
		return false;
	clientSession &buffer = sessions.at(client_fd);
	buffer.receiveBuffer.append(message,size);
	if (buffer.receiveBuffer.length() < ClientMessageHeaderSize)
	{
		return false;
	}
	std::uint32_t bufferLeft8;
	std::memcpy(&bufferLeft8, buffer.receiveBuffer.data(), 4);
	int dataLength = ntohl(bufferLeft8);
	return buffer.receiveBuffer.length()- ClientMessageHeaderSize >= dataLength;
}
namespace
{
    // 按字节读取大端整数，避免未对齐访问，也适用于 64 位字段。
    template <typename Integer>
    Integer ReadBigEndian(const char* bytes)
    {
        Integer value = 0;
        for (std::size_t i = 0; i < sizeof(Integer); ++i)
            value = static_cast<Integer>((value << 8) |
                static_cast<unsigned char>(bytes[i]));
        return value;
    }

    bool IsValidUtf8(const std::string& text)
    {
        std::size_t i = 0;
        while (i < text.size())
        {
            const unsigned char first = static_cast<unsigned char>(text[i++]);
            if (first <= 0x7f)
                continue;

            std::uint32_t codePoint = 0;
            std::size_t continuationCount = 0;
            std::uint32_t minimum = 0;
            if (first >= 0xc2 && first <= 0xdf)
            {
                codePoint = first & 0x1f;
                continuationCount = 1;
                minimum = 0x80;
            }
            else if (first >= 0xe0 && first <= 0xef)
            {
                codePoint = first & 0x0f;
                continuationCount = 2;
                minimum = 0x800;
            }
            else if (first >= 0xf0 && first <= 0xf4)
            {
                codePoint = first & 0x07;
                continuationCount = 3;
                minimum = 0x10000;
            }
            else
                return false;

            if (continuationCount > text.size() - i)
                return false;
            for (std::size_t j = 0; j < continuationCount; ++j)
            {
                const unsigned char next = static_cast<unsigned char>(text[i++]);
                if ((next & 0xc0) != 0x80)
                    return false;
                codePoint = (codePoint << 6) | (next & 0x3f);
            }
            if (codePoint < minimum || codePoint > 0x10ffff ||
                (codePoint >= 0xd800 && codePoint <= 0xdfff))
                return false;
        }
        return true;
    }
}

bool ProcessClientMessage(int client_fd)
{
    clientSession& session = sessions.at(client_fd);
    std::string& buffer = session.receiveBuffer;

    // 消息头未收齐，保留所有字节，等待后续接收。
    if (buffer.size() < ClientMessageHeaderSize)
        return false;

    ParsedClientMessage parsed;
    parsed.header.bodyLength = ReadBigEndian<std::uint32_t>(buffer.data());
    parsed.header.version = ReadBigEndian<std::uint16_t>(buffer.data() + 4);
    parsed.header.type = static_cast<ClientCommandType>(
        static_cast<std::uint8_t>(buffer[6]));

    if (parsed.header.version != ClientProtocolVersion)
        throw std::runtime_error("Unsupported protocol version");
    if (parsed.header.bodyLength > MaxClientMessageBodySize)
        throw std::runtime_error("Message body is too large");

    // 根据类型先检查正文最小长度，防止随后读取字段越界。
    const std::size_t bodySize = parsed.header.bodyLength;
    switch (parsed.header.type)
    {
    case ClientCommandType::CreateUserRequest:
        if (bodySize < 6)
            throw std::runtime_error("Registration body is too short");
        break;
    case ClientCommandType::LoginRequest:
        if (bodySize < 4)
            throw std::runtime_error("Login body is too short");
        break;
    case ClientCommandType::GroupChatRequest:
        if (bodySize < 8)
            throw std::runtime_error("Chat body is too short");
        break;
    case ClientCommandType::FileChunk:
        if (bodySize < 16 || bodySize - 16 > MaxFileChunkDataSize)
            throw std::runtime_error("Invalid file chunk size");
        break;
    case ClientCommandType::FileUploadRequest:
    case ClientCommandType::StreamUploadRequest:
        if (bodySize < 14)
            throw std::runtime_error("File upload request is too short");
        break;
    case ClientCommandType::FileDownloadRequest:
        if (bodySize != 16)
            throw std::runtime_error("Invalid file download request size");
        break;
    case ClientCommandType::FileUploadComplete:
    case ClientCommandType::FileUploadCancel:
        if (bodySize != 8)
            throw std::runtime_error("Invalid file upload control size");
        break;
    case ClientCommandType::SelfInformationRequest:
        if (bodySize != 0)
            throw std::runtime_error("Invalid self information request size");
        break;
    default:
        throw std::runtime_error("Unknown command type");
    }

    const std::size_t frameSize = ClientMessageHeaderSize + bodySize;
    if (buffer.size() < frameSize)
        return false;

    // 正文只覆盖当前帧，不包含后续帧。所有字段使用明确的字节长度。
    const char* body = buffer.data() + ClientMessageHeaderSize;
    switch (parsed.header.type)
    {
    case ClientCommandType::CreateUserRequest:
    {
        std::size_t offset = 0;
        auto readField = [&](std::string& field)
        {
            if (bodySize - offset < 2)
                throw std::runtime_error("Missing registration field length");
            const std::size_t length = ReadBigEndian<std::uint16_t>(body + offset);
            offset += 2;
            if (length > bodySize - offset)
                throw std::runtime_error("Invalid registration field length");
            field.assign(body + offset, length);
            offset += length;
        };
        readField(parsed.createUser.account);
        readField(parsed.createUser.password);
        readField(parsed.createUser.nickname);
        if (offset != bodySize)
            throw std::runtime_error("Unexpected registration data");
        break;
    }
    case ClientCommandType::LoginRequest:
    {
        std::size_t offset = 0;
        auto readField = [&](std::string& field)
        {
            if (bodySize - offset < 2)
                throw std::runtime_error("Missing login field length");
            const std::size_t length = ReadBigEndian<std::uint16_t>(body + offset);
            offset += 2;
            if (length > bodySize - offset)
                throw std::runtime_error("Invalid login field length");
            field.assign(body + offset, length);
            offset += length;
        };
        readField(parsed.login.account);
        readField(parsed.login.password);
        if (offset != bodySize)
            throw std::runtime_error("Unexpected login data");
        break;
    }
    case ClientCommandType::GroupChatRequest:
    {
        parsed.groupChat.roomId = ReadBigEndian<std::uint32_t>(body);
        const std::uint32_t length = ReadBigEndian<std::uint32_t>(body + 4);
        if (length != bodySize - 8)
            throw std::runtime_error("Invalid chat text length");
        parsed.groupChat.text.assign(body + 8, length);
        break;
    }
    case ClientCommandType::FileChunk:
        parsed.fileChunk.transferId = ReadBigEndian<std::uint64_t>(body);
        parsed.fileChunk.offset = ReadBigEndian<std::uint64_t>(body + 8);
        parsed.fileChunk.data.assign(body + 16, body + bodySize);
        break;
    case ClientCommandType::FileUploadRequest:
    case ClientCommandType::StreamUploadRequest:
    {
        parsed.fileUpload.roomId = ReadBigEndian<std::uint32_t>(body);
        parsed.fileUpload.fileSize = ReadBigEndian<std::uint64_t>(body + 4);
        const std::size_t nameLength = ReadBigEndian<std::uint16_t>(body + 12);
        if (nameLength != bodySize - 14)
            throw std::runtime_error("Invalid upload file name length");
        parsed.fileUpload.fileName.assign(body + 14, nameLength);
        break;
    }
    case ClientCommandType::FileUploadComplete:
        parsed.fileUploadComplete.transferId = ReadBigEndian<std::uint64_t>(body);
        break;
    case ClientCommandType::FileDownloadRequest:
        parsed.fileDownload.fileId = ReadBigEndian<std::uint64_t>(body);
        parsed.fileDownload.offset = ReadBigEndian<std::uint64_t>(body + 8);
        break;
    case ClientCommandType::FileUploadCancel:
        parsed.fileCancel.transferId = ReadBigEndian<std::uint64_t>(body);
        break;
    case ClientCommandType::SelfInformationRequest:
        break;
    default:
        throw std::runtime_error("Unknown command type");
    }

    // 全部解析成功后才提交结果并移除当前帧，后续消息留在缓冲区。
    // 登录权限、UTF-8 有效性及文件任务状态等校验交给业务层处理。
    session.parsedMessage = std::move(parsed);
    buffer.erase(0, frameSize);
    return true;
}
namespace
{
    bool LoadUserProfile(int client_fd, UserProfile& profile)
    {
        const auto it = sessions.find(client_fd);
        if (it == sessions.end() || !it->second.loggedIn || it->second.roomId == 0 ||
            it->second.account.empty() || it->second.account.size() > 64)
            return false;
        for (unsigned char ch : it->second.account)
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
                return false;

        timeval timeout{1, 0};
        std::unique_ptr<redisContext, decltype(&redisFree)> context(
            redisConnectWithTimeout("127.0.0.1", 6379, timeout), &redisFree);
        if (!context || context->err || redisSetTimeout(context.get(), timeout) != REDIS_OK)
            return false;

        const std::string key = "user:" + it->second.account;
        std::unique_ptr<redisReply, decltype(&freeReplyObject)> reply(
            static_cast<redisReply*>(redisCommand(context.get(),
                "HGET %b nickname", key.data(), key.size())), &freeReplyObject);
        if (!reply || reply->type != REDIS_REPLY_STRING || !reply->str ||
            reply->len == 0 || reply->len > 128)
            return false;

        const std::string nickname(reply->str, reply->len);
        if (!IsValidUtf8(nickname))
            return false;

        profile.roomId = it->second.roomId;
        profile.account = it->second.account;
        profile.nickname = nickname;
        return true;
    }
}

bool HandleQueryRequest(int client_fd, const ParsedClientMessage& parsed, UserProfile& profile)
{
    profile = UserProfile{};
    if (parsed.header.type != ClientCommandType::SelfInformationRequest ||
        parsed.header.bodyLength != 0 || !LoadUserProfile(client_fd, profile))
        return false;

    sessions.at(client_fd).nickname = profile.nickname;
    return true;
}
bool HandleLoginRequest(const ParsedClientMessage& parsed)
{
    const auto& user = parsed.login;
    if (user.account.empty() || user.account.size() > 64 ||
        user.password.size() < 8 || user.password.size() > 1024)
        return false;
    for (unsigned char ch : user.account)
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
            return false;
    if (sodium_init() < 0)
        return false;
    timeval timeout{1, 0};
    redisContext* context = redisConnectWithTimeout("127.0.0.1", 6379, timeout);
    if (!context || context->err)
    {
        if (context) redisFree(context);
        return false;
    }
    if (redisSetTimeout(context, timeout) != REDIS_OK)
    {
        redisFree(context);
        return false;
    }
    const std::string key = "user:" + user.account;
    redisReply* reply = static_cast<redisReply*>(redisCommand(context,
        "HGET %b password_hash", key.data(), key.size()));
    const bool success = reply &&
               reply->type == REDIS_REPLY_STRING && 
               reply->str &&
               //在redis数据库中保存的是$argon2id$v=19$m=65536,t=2,p=1$c29tZXNhbHQ$YWJjZGVm，crypto_pwhash_str_verify可以自动按照约定的分隔符进行验证
               crypto_pwhash_str_verify(reply->str, user.password.data(), user.password.size()) == 0; 
    if (reply) freeReplyObject(reply);
    redisFree(context);
    return success;
}
bool HandleChatRequest(int clientFd, int epollFd, const ParsedClientMessage& parsed)
{
    const auto sender = sessions.find(clientFd);
    if (sender == sessions.end() || !sender->second.loggedIn ||
        sender->second.roomId != DefaultChatRoomId ||
        parsed.groupChat.roomId != sender->second.roomId || parsed.groupChat.text.empty())
        return false;

    if (sender->second.nickname.empty())
    {
        UserProfile profile;
        if (!LoadUserProfile(clientFd, profile))
            return false;
        sender->second.nickname = profile.nickname;
    }
    if (parsed.groupChat.text.size() > MaxClientMessageBodySize - 12 -
        sender->second.account.size() - sender->second.nickname.size())
        return false;

    // 连接故障或发送队列超限时清理对应客户端。
    std::vector<int> failedClients;
    for (const auto& entry : sessions)
    {
        if (entry.first == clientFd || !entry.second.loggedIn ||
            entry.second.roomId != sender->second.roomId)
            continue;
        if (!SendGroupChatMessage(entry.first, epollFd, sender->second.roomId,
                                  sender->second.account, sender->second.nickname, parsed.groupChat.text))
            failedClients.push_back(entry.first);
    }
    //关闭发送信息失败的socket连接
    for (int failedFd : failedClients)
    {
        epoll_ctl(epollFd, EPOLL_CTL_DEL, failedFd, nullptr);
        close(failedFd);
        sessions.erase(failedFd);
    }
    return true;
}
namespace
{
    using RedisConnection = std::unique_ptr<redisContext, decltype(&redisFree)>;
    using RedisResponse = std::unique_ptr<redisReply, decltype(&freeReplyObject)>;

    RedisConnection OpenUploadRedis()
    {
        timeval timeout{1, 0};
        RedisConnection context(redisConnectWithTimeout("127.0.0.1", 6379, timeout), &redisFree);
        if (!context || context->err || redisSetTimeout(context.get(), timeout) != REDIS_OK)
            context.reset();
        return context;
    }

    struct UploadRecord
    {
        std::uint64_t fileId = 0;
        std::uint64_t roomId = 0;
        std::uint64_t fileSize = 0;
        std::uint64_t nextOffset = 0;
        std::string owner;
        std::string status;
    };

    bool ParseUploadNumber(const std::string& text, std::uint64_t& value)
    {
        if (text.empty()) return false;
        value = 0;
        for (char ch : text)
        {
            if (ch < '0' || ch > '9') return false;
            const unsigned int digit = static_cast<unsigned int>(ch - '0');
            if (value > (UINT64_MAX - digit) / 10) return false;
            value = value * 10 + digit;
        }
        return true;
    }

    std::string UploadFileKey(std::uint64_t fileId)
    {
        return "chat:file:" + std::to_string(fileId);
    }

    std::string UploadTransferKey(std::uint64_t transferId)
    {
        return "chat:transfer:" + std::to_string(transferId);
    }

    std::string UploadPath(std::uint64_t fileId, bool temporary)
    {
        return "filedata/" + std::to_string(fileId) + (temporary ? ".part" : "");
    }

    bool IsActiveDownloadTransferId(std::uint64_t transferId)
    {
        for (const auto& entry : sessions)
            if (entry.second.download && entry.second.download->transferId == transferId)
                return true;
        return false;
    }

    bool LoadUploadRecord(redisContext* context, std::uint64_t transferId,
        UploadRecord& record, FileTransferResult& result)
    {
        const std::string key = UploadTransferKey(transferId);
        RedisResponse reply(static_cast<redisReply*>(redisCommand(context,
            "HMGET %b fileId owner room size nextOffset status", key.data(), key.size())), &freeReplyObject);
        if (!reply || reply->type != REDIS_REPLY_ARRAY || reply->elements != 6)
        {
            result.errorMessage = "Could not read upload task from Redis";
            return false;
        }
        for (std::size_t i = 0; i < reply->elements; ++i)
        {
            if (!reply->element[i] || reply->element[i]->type != REDIS_REPLY_STRING || !reply->element[i]->str)
            {
                result.errorMessage = "Upload task does not exist or is invalid";
                return false;
            }
        }
        auto field = [&](std::size_t i) {
            return std::string(reply->element[i]->str, reply->element[i]->len);
        };
        if (!ParseUploadNumber(field(0), record.fileId) || record.fileId == 0 ||
            !ParseUploadNumber(field(2), record.roomId) ||
            !ParseUploadNumber(field(3), record.fileSize) ||
            !ParseUploadNumber(field(4), record.nextOffset) ||
            record.nextOffset > record.fileSize ||
            record.fileSize > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()))
        {
            result.errorMessage = "Upload task metadata is invalid";
            return false;
        }
        record.owner = field(1);
        record.status = field(5);
        result.transferId = transferId;
        return true;
    }

    bool CheckUploadOwner(const clientSession& session, const UploadRecord& record,
        FileTransferResult& result)
    {
        if (session.account.empty() || session.account != record.owner ||
            session.roomId == 0 || session.roomId != record.roomId)
        {
            result.errorMessage = "Upload task is not accessible to this session";
            return false;
        }
        result.fileId = record.fileId;
        result.nextOffset = record.nextOffset;
        return true;
    }

    bool UploadBytesMatch(int fd, const FileChunkBody& chunk)
    {
        std::vector<std::uint8_t> existing(chunk.data.size());
        std::size_t readBytes = 0;
        while (readBytes < existing.size())
        {
            const ssize_t count = pread(fd, existing.data() + readBytes, existing.size() - readBytes,
                static_cast<off_t>(chunk.offset + readBytes));
            if (count > 0) readBytes += static_cast<std::size_t>(count);
            else if (count < 0 && errno == EINTR) continue;
            else return false;
        }
        return existing == chunk.data;
    }

    bool CreateUploadTask(const clientSession& session, const FileUploadRequest& request,
        FileTransferResult& result)
    {
        if (session.account.empty() || session.roomId == 0 || request.roomId != session.roomId ||
            request.fileName.empty() || request.fileName.size() > 255 ||
            request.fileName == "." || request.fileName == ".." ||
            request.fileName.find('/') != std::string::npos ||
            request.fileName.find('\\') != std::string::npos ||
            request.fileName.find('\0') != std::string::npos || !IsValidUtf8(request.fileName) ||
            request.fileSize > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()))
        {
            result.errorMessage = "Invalid upload room, file name, or size";
            return false;
        }
        RedisConnection context = OpenUploadRedis();
        if (!context || sodium_init() < 0)
        {
            result.errorMessage = "Could not connect to Redis or initialize ID generation";
            return false;
        }
        // 两个 ID 的记录必须一起创建，避免并发分配时覆盖已有任务。
        const char* script = R"(
            if redis.call('EXISTS', KEYS[1], KEYS[2]) ~= 0 then return 0 end
            redis.call('HSET', KEYS[1], 'owner', ARGV[1], 'room', ARGV[2],
                'name', ARGV[3], 'size', ARGV[4], 'fileId', ARGV[5],
                'transferId', ARGV[6], 'status', 'uploading')
            redis.call('HSET', KEYS[2], 'owner', ARGV[1], 'room', ARGV[2],
                'size', ARGV[4], 'fileId', ARGV[5], 'nextOffset', '0', 'status', 'uploading')
            return 1
        )";
        for (int attempt = 0; attempt < 16; ++attempt)
        {
            std::uint64_t fileId = 0, transferId = 0;
            randombytes_buf(&fileId, sizeof(fileId));
            randombytes_buf(&transferId, sizeof(transferId));
            if (fileId == 0 || transferId == 0 || fileId == transferId ||
                IsActiveDownloadTransferId(transferId)) continue;
            const std::string temporary = UploadPath(fileId, true);
            const std::string finalPath = UploadPath(fileId, false);
            struct stat info{};
            if (lstat(finalPath.c_str(), &info) == 0) continue;
            if (errno != ENOENT)
            {
                result.errorMessage = "Could not check upload storage";
                return false;
            }
            const int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd == -1)
            {
                if (errno == EEXIST) continue;
                result.errorMessage = "Could not create temporary upload file";
                return false;
            }
            close(fd);
            const std::string fileKey = UploadFileKey(fileId);
            const std::string transferKey = UploadTransferKey(transferId);
            const std::string room = std::to_string(request.roomId);
            const std::string size = std::to_string(request.fileSize);
            const std::string file = std::to_string(fileId);
            const std::string transfer = std::to_string(transferId);
            RedisResponse reply(static_cast<redisReply*>(redisCommand(context.get(),
                "EVAL %s 2 %b %b %b %b %b %b %b %b", script,
                fileKey.data(), fileKey.size(), transferKey.data(), transferKey.size(),
                session.account.data(), session.account.size(), room.data(), room.size(),
                request.fileName.data(), request.fileName.size(), size.data(), size.size(),
                file.data(), file.size(), transfer.data(), transfer.size())), &freeReplyObject);
            if (reply && reply->type == REDIS_REPLY_INTEGER && reply->integer == 1)
            {
                result.fileId = fileId;
                result.transferId = transferId;
                return true;
            }
            unlink(temporary.c_str());
            if (reply && reply->type == REDIS_REPLY_INTEGER && reply->integer == 0) continue;
            result.errorMessage = "Could not create upload metadata in Redis";
            return false;
        }
        result.errorMessage = "Could not allocate an unused upload ID";
        return false;
    }

    bool WriteUploadChunk(const clientSession& session, const FileChunkBody& chunk, FileTransferResult& result)
    {
        result.transferId = chunk.transferId;
        RedisConnection context = OpenUploadRedis();
        if (!context) { result.errorMessage = "Could not connect to Redis"; return false; }
        UploadRecord record;
        if (!LoadUploadRecord(context.get(), chunk.transferId, record, result) ||
            !CheckUploadOwner(session, record, result)) return false;
        if (record.status != "uploading" || chunk.data.empty() || chunk.data.size() > MaxFileChunkDataSize ||
            chunk.offset > record.nextOffset || chunk.offset > record.fileSize ||
            chunk.data.size() > record.fileSize - chunk.offset ||
            (chunk.offset < record.nextOffset && chunk.data.size() > record.nextOffset - chunk.offset))
        {
            result.errorMessage = "Invalid upload state, offset, or chunk size";
            return false;
        }
        const std::string path = UploadPath(record.fileId, true);
        const int fd = open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd == -1) { result.errorMessage = "Could not open temporary upload file"; return false; }
        struct stat info{};
        if (fstat(fd, &info) == -1 || !S_ISREG(info.st_mode) || info.st_size < 0)
        {
            close(fd);
            result.errorMessage = "Could not inspect temporary upload file";
            return false;
        }
        const std::uint64_t actualSize = static_cast<std::uint64_t>(info.st_size);
        // 确认消息丢失时，允许客户端重发内容相同的已写入分块。
        if (chunk.offset < record.nextOffset)
        {
            const bool matches = actualSize == record.nextOffset && UploadBytesMatch(fd, chunk);
            close(fd);
            if (!matches) result.errorMessage = "Repeated upload chunk does not match saved data";
            return matches;
        }
        const std::uint64_t chunkEnd = chunk.offset + chunk.data.size();
        // 磁盘写入成功但 Redis 更新失败时，重试可重新确认同一分块。
        if (actualSize == chunkEnd)
        {
            if (!UploadBytesMatch(fd, chunk))
            {
                close(fd);
                result.errorMessage = "Upload chunk does not match unconfirmed data";
                return false;
            }
        }
        else if (actualSize != record.nextOffset)
        {
            close(fd);
            result.errorMessage = "Temporary file size does not match upload progress";
            return false;
        }
        std::size_t written = 0;
        while (actualSize == record.nextOffset && written < chunk.data.size())
        {
            const ssize_t count = pwrite(fd, chunk.data.data() + written, chunk.data.size() - written,
                static_cast<off_t>(record.nextOffset + written));
            if (count > 0) written += static_cast<std::size_t>(count);
            else if (count < 0 && errno == EINTR) continue;
            else
            {
                const bool rolledBack = ftruncate(fd, static_cast<off_t>(record.nextOffset)) == 0;
                close(fd);
                result.errorMessage = rolledBack ? "Could not write upload chunk"
                    : "Could not write or roll back upload chunk; recovery required";
                return false;
            }
        }
        if (close(fd) == -1)
        {
            result.errorMessage = "Could not close upload file; retry the chunk";
            return false;
        }
        const std::uint64_t next = chunkEnd;
        const std::string key = UploadTransferKey(chunk.transferId);
        const std::string offset = std::to_string(next);
        RedisResponse reply(static_cast<redisReply*>(redisCommand(context.get(),
            "HSET %b nextOffset %b", key.data(), key.size(), offset.data(), offset.size())), &freeReplyObject);
        if (!reply || reply->type != REDIS_REPLY_INTEGER)
        {
            result.errorMessage = "Chunk written but Redis progress update failed; recovery required";
            return false;
        }
        result.nextOffset = next;
        return true;
    }

    bool FinishUploadTask(const clientSession& session, const FileUploadCompleteRequest& request, FileTransferResult& result)
    {
        result.transferId = request.transferId;
        RedisConnection context = OpenUploadRedis();
        if (!context) { result.errorMessage = "Could not connect to Redis"; return false; }
        UploadRecord record;
        if (!LoadUploadRecord(context.get(), request.transferId, record, result) ||
            !CheckUploadOwner(session, record, result)) return false;
        const std::string temporary = UploadPath(record.fileId, true);
        const std::string finalPath = UploadPath(record.fileId, false);
        struct stat finalInfo{};
        if (record.status == "completed")
        {
            if (lstat(finalPath.c_str(), &finalInfo) == 0 && S_ISREG(finalInfo.st_mode) &&
                finalInfo.st_size >= 0 && static_cast<std::uint64_t>(finalInfo.st_size) == record.fileSize)
            {
                struct stat temporaryInfo{};
                if (lstat(temporary.c_str(), &temporaryInfo) == 0 &&
                    temporaryInfo.st_dev == finalInfo.st_dev && temporaryInfo.st_ino == finalInfo.st_ino &&
                    unlink(temporary.c_str()) == -1 && errno != ENOENT)
                {
                    result.errorMessage = "Upload published but temporary file cleanup failed";
                    return false;
                }
                return true;
            }
            result.errorMessage = "Completed upload file is missing or invalid";
            return false;
        }
        if (record.status != "uploading" || record.nextOffset != record.fileSize)
        {
            result.errorMessage = "Upload is not complete";
            return false;
        }
        struct stat tempInfo{};
        if (lstat(temporary.c_str(), &tempInfo) == -1 || !S_ISREG(tempInfo.st_mode) ||
            tempInfo.st_size < 0 || static_cast<std::uint64_t>(tempInfo.st_size) != record.fileSize)
        {
            result.errorMessage = "Temporary upload file is missing or has an invalid size";
            return false;
        }
        // 使用硬链接发布，避免覆盖已有文件；Redis 更新成功后移除临时名。
        if (link(temporary.c_str(), finalPath.c_str()) == -1)
        {
            if (errno != EEXIST || lstat(finalPath.c_str(), &finalInfo) == -1 ||
                tempInfo.st_dev != finalInfo.st_dev || tempInfo.st_ino != finalInfo.st_ino)
            {
                result.errorMessage = "Could not publish upload file";
                return false;
            }
        }
        const std::string fileKey = UploadFileKey(record.fileId);
        const std::string transferKey = UploadTransferKey(request.transferId);
        const char* script = R"(
            if redis.call('HGET', KEYS[1], 'status') ~= 'uploading' or
               redis.call('HGET', KEYS[2], 'status') ~= 'uploading' then return 0 end
            redis.call('HSET', KEYS[1], 'status', 'available')
            redis.call('HSET', KEYS[2], 'status', 'completed')
            return 1
        )";
        RedisResponse reply(static_cast<redisReply*>(redisCommand(context.get(),
            "EVAL %s 2 %b %b", script, fileKey.data(), fileKey.size(),
            transferKey.data(), transferKey.size())), &freeReplyObject);
        if (!reply || reply->type != REDIS_REPLY_INTEGER || reply->integer != 1)
        {
            result.errorMessage = "Could not finalize upload metadata in Redis";
            return false;
        }
        if (unlink(temporary.c_str()) == -1 && errno != ENOENT)
        {
            result.errorMessage = "Upload published but temporary file cleanup failed";
            return false;
        }
        return true;
    }

    bool CancelUploadTask(const clientSession& session, const FileCancelRequest& request, FileTransferResult& result)
    {
        result.transferId = request.transferId;
        RedisConnection context = OpenUploadRedis();
        if (!context) { result.errorMessage = "Could not connect to Redis"; return false; }
        UploadRecord record;
        if (!LoadUploadRecord(context.get(), request.transferId, record, result) ||
            !CheckUploadOwner(session, record, result)) return false;
        if (record.status != "uploading" && record.status != "cancelled")
        {
            result.errorMessage = "Upload task cannot be cancelled";
            return false;
        }
        const std::string fileKey = UploadFileKey(record.fileId);
        const std::string transferKey = UploadTransferKey(request.transferId);
        const char* script = R"(
            local state = redis.call('HGET', KEYS[2], 'status')
            if state ~= 'uploading' and state ~= 'cancelled' then return 0 end
            redis.call('HSET', KEYS[1], 'status', 'cancelled')
            redis.call('HSET', KEYS[2], 'status', 'cancelled')
            return 1
        )";
        RedisResponse reply(static_cast<redisReply*>(redisCommand(context.get(),
            "EVAL %s 2 %b %b", script, fileKey.data(), fileKey.size(),
            transferKey.data(), transferKey.size())), &freeReplyObject);
        if (!reply || reply->type != REDIS_REPLY_INTEGER || reply->integer != 1)
        {
            result.errorMessage = "Could not cancel upload metadata in Redis";
            return false;
        }
        const std::string temporary = UploadPath(record.fileId, true);
        const std::string finalPath = UploadPath(record.fileId, false);
        struct stat temporaryInfo{}, finalInfo{};
        if (lstat(temporary.c_str(), &temporaryInfo) == 0 && lstat(finalPath.c_str(), &finalInfo) == 0 &&
            temporaryInfo.st_dev == finalInfo.st_dev && temporaryInfo.st_ino == finalInfo.st_ino &&
            unlink(finalPath.c_str()) == -1 && errno != ENOENT)
        {
            result.errorMessage = "Could not remove unpublished upload file";
            return false;
        }
        if (unlink(temporary.c_str()) == -1 && errno != ENOENT)
        {
            result.errorMessage = "Could not remove temporary upload file";
            return false;
        }
        RedisResponse removed(static_cast<redisReply*>(redisCommand(context.get(),
            "DEL %b %b", fileKey.data(), fileKey.size(), transferKey.data(), transferKey.size())), &freeReplyObject);
        if (!removed || removed->type != REDIS_REPLY_INTEGER)
        {
            result.errorMessage = "Could not remove cancelled upload metadata";
            return false;
        }
        return true;
    }
}

bool CancelStreamUploadRecord(const std::string& account, std::uint32_t roomId, std::uint64_t transferId)
{
    clientSession session;
    session.account = account;
    session.roomId = roomId;
    FileCancelRequest request;
    request.transferId = transferId;
    FileTransferResult result;
    return CancelUploadTask(session, request, result);
}

bool CompleteStreamUpload(int clientFd, std::uint64_t transferId, std::uint64_t size, FileTransferResult& result)
{
    result = FileTransferResult{};
    result.transferId = transferId;
    const auto session = sessions.find(clientFd);
    if (session == sessions.end() || !session->second.loggedIn)
    {
        result.errorMessage = "Client is not authenticated";
        return false;
    }
    RedisConnection context = OpenUploadRedis();
    if (!context) { result.errorMessage = "Could not connect to Redis"; return false; }
    UploadRecord record;
    if (!LoadUploadRecord(context.get(), transferId, record, result) ||
        !CheckUploadOwner(session->second, record, result)) return false;
    if (record.status != "uploading" || record.nextOffset != 0 || record.fileSize != size)
    {
        result.errorMessage = "Upload metadata changed during stream";
        return false;
    }
    const std::string key = UploadTransferKey(transferId);
    const std::string value = std::to_string(size);
    const char* script = R"(
        if redis.call('HGET', KEYS[1], 'status') ~= 'uploading' or
           redis.call('HGET', KEYS[1], 'nextOffset') ~= '0' or
           redis.call('HGET', KEYS[1], 'size') ~= ARGV[1] then return 0 end
        redis.call('HSET', KEYS[1], 'nextOffset', ARGV[1])
        return 1
    )";
    RedisResponse reply(static_cast<redisReply*>(redisCommand(context.get(),
        "EVAL %s 1 %b %b", script, key.data(), key.size(), value.data(), value.size())), &freeReplyObject);
    if (!reply || reply->type != REDIS_REPLY_INTEGER || reply->integer != 1)
    {
        result.errorMessage = "Could not update streamed upload progress in Redis";
        return false;
    }
    FileUploadCompleteRequest request;
    request.transferId = transferId;
    return FinishUploadTask(session->second, request, result);
}

bool HandleFileSendRequest(int clientFd, FileUploadOperation operation,
    const ParsedClientMessage& parsed, FileTransferResult& result)
{
    result = FileTransferResult{};
    if (operation == FileUploadOperation::Chunk) result.transferId = parsed.fileChunk.transferId;
    else if (operation == FileUploadOperation::Complete) result.transferId = parsed.fileUploadComplete.transferId;
    else if (operation == FileUploadOperation::Cancel) result.transferId = parsed.fileCancel.transferId;
    const auto it = sessions.find(clientFd);
    if (it == sessions.end() || !it->second.loggedIn)
    {
        result.errorMessage = "Client is not authenticated";
        return false;
    }

    switch (operation)
    {
    case FileUploadOperation::Create:
        if (parsed.header.type != ClientCommandType::FileUploadRequest &&
            parsed.header.type != ClientCommandType::StreamUploadRequest)
        {
            result.errorMessage = "Invalid file upload request type";
            return false;
        }
        return CreateUploadTask(it->second, parsed.fileUpload, result);
    case FileUploadOperation::Chunk:
        if (parsed.header.type != ClientCommandType::FileChunk)
        {
            result.errorMessage = "Invalid file chunk message type";
            return false;
        }
        return WriteUploadChunk(it->second, parsed.fileChunk, result);
    case FileUploadOperation::Complete:
        if (parsed.header.type != ClientCommandType::FileUploadComplete)
        {
            result.errorMessage = "Invalid file upload completion type";
            return false;
        }
        return FinishUploadTask(it->second, parsed.fileUploadComplete, result);
    case FileUploadOperation::Cancel:
        if (parsed.header.type != ClientCommandType::FileUploadCancel)
        {
            result.errorMessage = "Invalid file upload cancellation type";
            return false;
        }
        return CancelUploadTask(it->second, parsed.fileCancel, result);
    default:
        result.errorMessage = "Unknown file upload operation";
        return false;
    }
}
namespace
{
    void DescribeDownload(const FileDownloadTask& task, FileTransferResult& result)
    {
        result.fileId = task.fileId;
        result.transferId = task.transferId;
        result.nextOffset = task.nextOffset;
        result.fileSize = task.fileSize;
        result.fileName = task.fileName;
        result.offset = task.nextOffset;
    }

    bool CheckDownloadFile(const FileDownloadTask& task, FileTransferResult& result)
    {
        struct stat info{};
        if (fstat(task.fd, &info) == -1 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
            static_cast<std::uint64_t>(info.st_size) != task.fileSize)
        {
            result.errorMessage = "Download file is missing, changed, or invalid";
            return false;
        }
        return true;
    }

    bool StartDownloadTask(clientSession& session, const FileDownloadRequest& request,
        FileTransferResult& result)
    {
        result.fileId = request.fileId;
        if (session.download)
        {
            result.errorMessage = "A download is already active on this connection";
            return false;
        }
        if (request.fileId == 0)
        {
            result.errorMessage = "Invalid download file ID";
            return false;
        }
        RedisConnection context = OpenUploadRedis();
        if (!context)
        {
            result.errorMessage = "Could not connect to Redis";
            return false;
        }
        const std::string key = UploadFileKey(request.fileId);
        RedisResponse reply(static_cast<redisReply*>(redisCommand(context.get(),
            "HMGET %b fileId room name size status", key.data(), key.size())), &freeReplyObject);
        if (!reply || reply->type != REDIS_REPLY_ARRAY || reply->elements != 5)
        {
            result.errorMessage = "Could not read file metadata from Redis";
            return false;
        }
        for (std::size_t i = 0; i < reply->elements; ++i)
        {
            if (!reply->element[i] || reply->element[i]->type != REDIS_REPLY_STRING || !reply->element[i]->str)
            {
                result.errorMessage = "File does not exist or its metadata is invalid";
                return false;
            }
        }
        auto field = [&](std::size_t i) {
            return std::string(reply->element[i]->str, reply->element[i]->len);
        };
        std::uint64_t storedFileId = 0, roomId = 0, fileSize = 0;
        const std::string fileName = field(2);
        if (!ParseUploadNumber(field(0), storedFileId) || storedFileId != request.fileId ||
            !ParseUploadNumber(field(1), roomId) || !ParseUploadNumber(field(3), fileSize) ||
            fileSize > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) ||
            fileName.empty() || fileName.size() > 255 || !IsValidUtf8(fileName))
        {
            result.errorMessage = "File metadata is invalid";
            return false;
        }
        if (roomId != session.roomId || field(4) != "available")
        {
            result.errorMessage = "File is not available to this room";
            return false;
        }
        if (request.offset > fileSize)
        {
            result.errorMessage = "Download offset exceeds file size";
            return false;
        }
        std::shared_ptr<FileDownloadTask> task(new FileDownloadTask);
        task->fileId = request.fileId;
        task->fileSize = fileSize;
        task->nextOffset = request.offset;
        task->roomId = session.roomId;
        task->account = session.account;
        task->fileName = fileName;
        // 非阻塞打开可避免异常路径为 FIFO 时阻塞事件循环。
        task->fd = open(UploadPath(request.fileId, false).c_str(),
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (task->fd == -1 || !CheckDownloadFile(*task, result))
        {
            if (result.errorMessage.empty()) result.errorMessage = "Could not open download file";
            return false;
        }
        if (sodium_init() < 0)
        {
            result.errorMessage = "Could not initialize download ID generation";
            return false;
        }
        for (int attempt = 0; attempt < 16; ++attempt)
        {
            std::uint64_t transferId = 0;
            randombytes_buf(&transferId, sizeof(transferId));
            if (transferId == 0 || transferId == task->fileId) continue;
            if (IsActiveDownloadTransferId(transferId)) continue;
            const std::string transferKey = UploadTransferKey(transferId);
            RedisResponse existing(static_cast<redisReply*>(redisCommand(context.get(),
                "EXISTS %b", transferKey.data(), transferKey.size())), &freeReplyObject);
            if (!existing || existing->type != REDIS_REPLY_INTEGER)
            {
                result.errorMessage = "Could not check download ID in Redis";
                return false;
            }
            if (existing->integer != 0) continue;
            task->transferId = transferId;
            DescribeDownload(*task, result);
            session.download = std::move(task);
            return true;
        }
        result.errorMessage = "Could not allocate an unused download ID";
        return false;
    }

    bool ReadDownloadChunk(FileDownloadTask& task, FileTransferResult& result)
    {
        if (!CheckDownloadFile(task, result)) return false;
        const std::uint64_t remaining = task.fileSize - task.nextOffset;
        const std::size_t size = static_cast<std::size_t>(remaining > MaxFileChunkDataSize
            ? MaxFileChunkDataSize : remaining);
        result.data.resize(size);
        std::size_t received = 0;
        while (received < size)
        {
            //从服务器磁盘开始读取数据，存入到result.data的指定偏移处
            const ssize_t count = pread(task.fd, result.data.data() + received, size - received,
                static_cast<off_t>(task.nextOffset + received));
            if (count > 0) received += static_cast<std::size_t>(count);
            else if (count < 0 && errno == EINTR) continue;
            else
            {
                result.data.clear();
                result.errorMessage = "Could not read download chunk";
                return false;
            }
        }
        task.nextOffset += size;
        result.nextOffset = task.nextOffset;
        return true;
    }

    bool FinishDownloadTask(const FileDownloadTask& task, FileTransferResult& result)
    {
        if (task.nextOffset != task.fileSize)
        {
            result.errorMessage = "Download is not complete";
            return false;
        }
        return CheckDownloadFile(task, result);
    }
}

bool IsFileDownloadTask(int clientFd, std::uint64_t transferId)
{
    const auto it = sessions.find(clientFd);
    return it != sessions.end() && it->second.download && it->second.download->transferId == transferId;
}

bool HandleFileDownLoadRequest(int clientFd, FileDownloadOperation operation,
    const ParsedClientMessage& parsed, FileTransferResult& result)
{
    result = FileTransferResult{};
    const auto it = sessions.find(clientFd);
    if (it == sessions.end() || !it->second.loggedIn || it->second.account.empty() || it->second.roomId == 0)
    {
        if (it != sessions.end()) it->second.download.reset();
        result.errorMessage = "Client is not authenticated";
        return false;
    }
    clientSession& session = it->second;
    switch (operation)
    {
    case FileDownloadOperation::Request:
        if (parsed.header.type != ClientCommandType::FileDownloadRequest)
        {
            result.errorMessage = "Invalid file download request type";
            return false;
        }
        return StartDownloadTask(session, parsed.fileDownload, result);
    case FileDownloadOperation::Chunk:
    case FileDownloadOperation::Complete:
    case FileDownloadOperation::Cancel:
        break;
    default:
        result.errorMessage = "Unknown file download operation";
        return false;
    }
    const ClientCommandType expectedType = operation == FileDownloadOperation::Chunk
        ? ClientCommandType::FileDownloadChunk : operation == FileDownloadOperation::Complete
        ? ClientCommandType::FileDownloadComplete : ClientCommandType::FileUploadCancel;
    if (parsed.header.type != expectedType || !session.download)
    {
        result.errorMessage = "Invalid download operation or missing download task";
        return false;
    }
    FileDownloadTask& task = *session.download;
    if (task.account != session.account || task.roomId != session.roomId)
    {
        session.download.reset();
        result.errorMessage = "Download task is not accessible to this session";
        return false;
    }
    DescribeDownload(task, result);
    if (operation == FileDownloadOperation::Cancel)
    {
        if (parsed.fileCancel.transferId != task.transferId)
        {
            result.errorMessage = "Download task ID does not match";
            return false;
        }
        session.download.reset();
        return true;
    }
    const bool succeeded = operation == FileDownloadOperation::Chunk
        ? ReadDownloadChunk(task, result) : FinishDownloadTask(task, result);
    if (!succeeded || operation == FileDownloadOperation::Complete)
        session.download.reset();
    return succeeded;
}
bool HandleCreateUserRequest(const ParsedClientMessage& parsed)
{
    const auto& user = parsed.createUser;
    // 限制输入大小，账号采用简单的 ASCII 字符集。
    if (user.account.empty() || user.account.size() > 64 ||
        user.password.size() < 8 || user.password.size() > 1024 ||
        user.nickname.empty() || user.nickname.size() > 128)
        return false;
    for (unsigned char ch : user.account)
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
            return false;
    //初始化libsodium密码学库
    if (sodium_init() < 0)
        return false;
    char passwordHash[crypto_pwhash_STRBYTES];
    if (crypto_pwhash_str_alg(
        passwordHash,                     // 输出：生成的哈希字符串
        user.password.data(),             // 输入：用户密码的字节
        user.password.size(),             // 输入：密码的字节数
        crypto_pwhash_OPSLIMIT_INTERACTIVE, // 计算量参数
        crypto_pwhash_MEMLIMIT_INTERACTIVE, // 内存使用量参数
        crypto_pwhash_ALG_ARGON2ID13       // 使用 Argon2id 算法
        ) != 0)
        return false;

    timeval timeout{1, 0}; //表示的值为1秒+0微妙
    redisContext* context = redisConnectWithTimeout("127.0.0.1", 6379, timeout);
    if (!context || context->err)
    {
        if (context) redisFree(context);
        return false;
    }
    if (redisSetTimeout(context, timeout) != REDIS_OK)
    {
        redisFree(context);
        return false;
    }
    // Lua 脚本在 Redis 内原子执行，避免并发注册覆盖已有用户。
    const char* script = R"(
        if redis.call('EXISTS', KEYS[1]) == 1 then
            return 0
        end

        redis.call('HSET', KEYS[1],
            'account', ARGV[1],
            'nickname', ARGV[2],
            'password_hash', ARGV[3])

        return 1
    )";
    const std::string key = "user:" + user.account;
    //redisCommand 会把C++中的值按顺序传递给Lua脚本
    /*EVAL% s    1 % b % b % b % s
        脚本  数量  键名     账号     昵称     密码哈希
        KEYS[1]  ARGV[1]  ARGV[2]  ARGV[3]*/
    //%b指的是要求按照指定的字节长度传递数据
    redisReply* reply = static_cast<redisReply*>(
        redisCommand(context,
            "EVAL %s 1 %b %b %b %s",
            script,
            key.data(), key.size(),
            user.account.data(), user.account.size(),
            user.nickname.data(), user.nickname.size(),
            passwordHash)
        );
    const bool success =
        reply &&  //检查是否收到了响应
        reply->type == REDIS_REPLY_INTEGER &&  //检查收到的响应是否为整数
        reply->integer == 1;  //收到的响应是否为1
    if (reply) freeReplyObject(reply);
    redisFree(context);
    return success;
}

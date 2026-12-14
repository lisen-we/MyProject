#pragma once
#include <unordered_map>
#include <string>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <memory>

// 类型字节的高 5 位表示类别，低 3 位表示操作；文本使用 UTF-8 编码。
enum class ClientMessageCategory : std::uint8_t
{
    Login = 1,
    GroupChat = 2,
    FileTransfer = 3,
    CreateUser = 4,
    SelfInformation = 5,
    StreamUpload = 6
};

enum class FileUploadOperation : std::uint8_t
{
    Create = 1,
    Chunk = 2,
    Complete = 3,
    Cancel = 4
};

enum class FileDownloadOperation : std::uint8_t
{
    Cancel = 4,
    Request = 5,
    Chunk = 6,
    Complete = 7
};

// 仅用于已定义的类别和操作：类别范围 0..31，操作范围 0..7。
constexpr std::uint8_t EncodeClientCommandType(ClientMessageCategory category,
    std::uint8_t operation = 0)
{
    return static_cast<std::uint8_t>((static_cast<std::uint8_t>(category) << 3) | operation);
}

enum class ClientCommandType : std::uint8_t
{
    LoginRequest = EncodeClientCommandType(ClientMessageCategory::Login),
    GroupChatRequest = EncodeClientCommandType(ClientMessageCategory::GroupChat),
    FileUploadRequest = EncodeClientCommandType(ClientMessageCategory::FileTransfer,
        static_cast<std::uint8_t>(FileUploadOperation::Create)),
    FileChunk = EncodeClientCommandType(ClientMessageCategory::FileTransfer,
        static_cast<std::uint8_t>(FileUploadOperation::Chunk)),
    FileUploadComplete = EncodeClientCommandType(ClientMessageCategory::FileTransfer,
        static_cast<std::uint8_t>(FileUploadOperation::Complete)),
    FileUploadCancel = EncodeClientCommandType(ClientMessageCategory::FileTransfer,
        static_cast<std::uint8_t>(FileUploadOperation::Cancel)),
    FileDownloadRequest = EncodeClientCommandType(ClientMessageCategory::FileTransfer,
        static_cast<std::uint8_t>(FileDownloadOperation::Request)), // 0x1D
    FileDownloadChunk = EncodeClientCommandType(ClientMessageCategory::FileTransfer,
        static_cast<std::uint8_t>(FileDownloadOperation::Chunk)), // 0x1E
    FileDownloadComplete = EncodeClientCommandType(ClientMessageCategory::FileTransfer,
        static_cast<std::uint8_t>(FileDownloadOperation::Complete)), // 0x1F
    CreateUserRequest = EncodeClientCommandType(ClientMessageCategory::CreateUser),
    SelfInformationRequest = EncodeClientCommandType(ClientMessageCategory::SelfInformation),
    StreamUploadRequest = EncodeClientCommandType(ClientMessageCategory::StreamUpload)
};

constexpr ClientMessageCategory GetClientMessageCategory(ClientCommandType type)
{
    return static_cast<ClientMessageCategory>(static_cast<std::uint8_t>(type) >> 3);
}

constexpr std::uint8_t GetClientMessageOperation(ClientCommandType type)
{
    return static_cast<std::uint8_t>(type) & 0x07;
}

constexpr std::uint16_t ClientProtocolVersion = 3;
constexpr std::size_t ClientMessageHeaderSize = 7;
constexpr std::uint32_t MaxClientMessageBodySize = 256u * 1024u;
constexpr std::uint32_t DefaultChatRoomId = 1;
constexpr std::size_t MaxFileChunkDataSize = 64u * 1024u;

// 消息头布局：正文长度（4 字节）、版本（2 字节）、类别及操作（1 字节）。
// 多字节整数使用大端序，正文长度不包含 7 字节消息头。
// 请求和响应共用类型字节，通过传输方向和正文格式区分。
// 结构体只保存解析结果，不能直接发送其内存。
struct ClientMessageHeader
{
    std::uint32_t bodyLength = 0;
    std::uint16_t version = ClientProtocolVersion;
    ClientCommandType type = ClientCommandType::LoginRequest;
};

// 登录正文：账号和密码，分别由 2 字节大端长度和 UTF-8 字节组成。
struct LoginRequestBody
{
    std::string account;
    std::string password;
};

// 注册正文依次为账号、密码、昵称，每项由 2 字节大端长度和 UTF-8 字节组成。
struct CreateUserRequestBody
{
    std::string account;
    std::string password;
    std::string nickname;
};

// 群聊正文：聊天室 ID（4 字节）、文本长度（4 字节）和文本字节。
struct GroupChatRequestBody
{
    std::uint32_t roomId = 0;
    std::string text;
};

// 文件正文：传输 ID（8 字节）、文件偏移（8 字节）和文件字节。
// 文件数据长度等于正文长度减去 16，最多 64 KiB。
// 文件偏移按原始文件字节数计算，从零开始。
// 接收文件分块前，业务层需要先创建对应的文件传输任务。
struct FileChunkBody
{
    std::uint64_t transferId = 0;
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> data;
};

// 创建上传正文：房间 ID（4）、文件大小（8）、文件名长度（2）及 UTF-8 文件名。
struct FileUploadRequest
{
    std::uint32_t roomId = 0;
    std::string fileName;
    std::uint64_t fileSize = 0;
};

using FileUploadChunk = FileChunkBody;

struct FileUploadCompleteRequest
{
    std::uint64_t transferId = 0;
};

struct FileDownloadRequest
{
    std::uint64_t fileId = 0;
    std::uint64_t offset = 0;
};

struct FileCancelRequest
{
    std::uint64_t transferId = 0;
};

struct FileTransferResult
{
    std::uint64_t fileId = 0;
    std::uint64_t transferId = 0;
    std::uint64_t nextOffset = 0;
    std::string errorMessage;
    // 下载响应和分块使用的字段；上传响应的网络格式保持不变。
    std::uint64_t fileSize = 0;
    std::string fileName;
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> data;
};

// 根据 header.type 读取对应的正文成员，其他成员保持默认值。
struct ParsedClientMessage
{
    ClientMessageHeader header;
    LoginRequestBody login;
    CreateUserRequestBody createUser;
    GroupChatRequestBody groupChat;
    FileChunkBody fileChunk;
    FileUploadRequest fileUpload;
    FileUploadCompleteRequest fileUploadComplete;
    FileDownloadRequest fileDownload;
    FileCancelRequest fileCancel;
};

struct UserProfile
{
    std::uint32_t roomId = 0;
    std::string account;
    std::string nickname;
};

struct FileDownloadTask;

struct clientSession
{
    bool loggedIn = false;
    std::uint32_t roomId = 0; // 0 表示未加入聊天室。
    std::string account;      // 用户的账号
    std::string nickname;     // 当前会话中缓存的昵称。
	std::string receiveBuffer;
    std::string sendBuffer; // 尚未全部发送的数据。
    std::size_t sendOffset = 0;
    // 每次成功解析后覆盖；业务层应在下一次解析前处理或复制该结果。
    ParsedClientMessage parsedMessage;
    // 任务持有文件句柄；连接清理时自动释放。
    std::shared_ptr<FileDownloadTask> download;
    std::shared_ptr<int> identity = std::make_shared<int>(0);
	clientSession()
	{
		receiveBuffer.reserve(4 * 1024);
	}
};
extern std::unordered_map<int, clientSession> sessions;
bool AppendClientMessage(int client_fd, char* message,int size);
bool ProcessClientMessage(int client_fd);
bool HandleCreateUserRequest(const ParsedClientMessage& parsed);
bool HandleLoginRequest(const ParsedClientMessage& parsed);
bool HandleChatRequest(int clientFd, int epollFd, const ParsedClientMessage& parsed);
bool HandleFileSendRequest(int clientFd, FileUploadOperation operation,
    const ParsedClientMessage& parsed, FileTransferResult& result);
bool CompleteStreamUpload(int clientFd, std::uint64_t transferId, std::uint64_t size, FileTransferResult& result);
bool CancelStreamUploadRecord(const std::string& account, std::uint32_t roomId, std::uint64_t transferId);
bool HandleFileDownLoadRequest(int clientFd, FileDownloadOperation operation,
    const ParsedClientMessage& parsed, FileTransferResult& result);
bool IsFileDownloadTask(int clientFd, std::uint64_t transferId);
bool HandleQueryRequest(int client_fd, const ParsedClientMessage& parsed, UserProfile& profile);

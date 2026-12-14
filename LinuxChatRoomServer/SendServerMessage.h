#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <array>
struct UserProfile;
struct FileTransferResult;
enum class ClientCommandType : std::uint8_t;

// 文件传输数据模型；不能直接发送结构体内存。
struct FileUploadResponse
{
    bool succeeded = false;
    std::uint64_t transferId = 0;
};

struct FileAvailableNotification
{
    std::uint64_t transferId = 0;
    std::uint32_t roomId = 0;
    std::string senderAccount;
    std::string senderNickname;
    std::string fileName;
    std::uint64_t fileSize = 0;
};

struct FileDownloadChunk
{
    std::uint64_t transferId = 0;
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> data;
};

struct FileTransferStatus
{
    std::uint64_t transferId = 0;
    bool succeeded = false;
    std::uint64_t nextOffset = 0;
    std::string errorMessage;
};

bool SendCreateUserResponse(int clientFd, int epollFd, bool registered);
bool SendUserLoginResponse(int clientFd, int epollFd, bool loggedIn);

bool SendSelfInformationResponse(int clientFd, int epollFd, bool succeeded, const UserProfile& profile);
bool FlushClientSendBuffer(int clientFd, int epollFd);
bool SendGroupChatMessage(int clientFd, int epollFd, std::uint32_t roomId,
    const std::string& account, const std::string& nickname, const std::string& text);
bool SendFileTransferResult(int clientFd, int epollFd, ClientCommandType type,
    bool succeeded, const FileTransferResult& result);
bool SendFileDownloadResponse(int clientFd, int epollFd, bool succeeded,
    const FileTransferResult& result);
bool SendStreamUploadResponse(int clientFd, int epollFd, bool succeeded, const FileTransferResult& result,
    std::uint16_t port, const std::array<unsigned char, 16>& token);

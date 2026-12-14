#pragma once

#include "SelfInformation.h"
#include <QtCore/QByteArray>
#include <QtCore/QString>

constexpr quint16 MessageProtocolVersion = 3;
constexpr int MessageHeaderSize = 7;
// 类型字节：高 5 位为类别，低 3 位为操作；取值与服务器协议一致。
enum class ClientMessageCategory : quint8
{
    Login = 1, GroupChat = 2, FileTransfer = 3, CreateUser = 4, SelfInformation = 5, StreamUpload = 6
};

enum class FileUploadOperation : quint8
{
    Create = 1, Chunk = 2, Complete = 3, Cancel = 4
};

enum class FileDownloadOperation : quint8
{
    Cancel = 4, Request = 5, Chunk = 6, Complete = 7
};

constexpr quint8 EncodeClientCommandType(ClientMessageCategory category, quint8 operation = 0)
{
    return static_cast<quint8>((static_cast<quint8>(category) << 3) | operation);
}

enum class ClientCommandType : quint8
{
    LoginRequest = EncodeClientCommandType(ClientMessageCategory::Login),
    GroupChatRequest = EncodeClientCommandType(ClientMessageCategory::GroupChat),
    FileUploadRequest = EncodeClientCommandType(ClientMessageCategory::FileTransfer, static_cast<quint8>(FileUploadOperation::Create)),
    FileChunk = EncodeClientCommandType(ClientMessageCategory::FileTransfer, static_cast<quint8>(FileUploadOperation::Chunk)),
    FileUploadComplete = EncodeClientCommandType(ClientMessageCategory::FileTransfer, static_cast<quint8>(FileUploadOperation::Complete)),
    FileUploadCancel = EncodeClientCommandType(ClientMessageCategory::FileTransfer, static_cast<quint8>(FileUploadOperation::Cancel)),
    FileDownloadRequest = EncodeClientCommandType(ClientMessageCategory::FileTransfer, static_cast<quint8>(FileDownloadOperation::Request)),
    FileDownloadChunk = EncodeClientCommandType(ClientMessageCategory::FileTransfer, static_cast<quint8>(FileDownloadOperation::Chunk)),
    FileDownloadComplete = EncodeClientCommandType(ClientMessageCategory::FileTransfer, static_cast<quint8>(FileDownloadOperation::Complete)),
    CreateUserRequest = EncodeClientCommandType(ClientMessageCategory::CreateUser),
    SelfInformationRequest = EncodeClientCommandType(ClientMessageCategory::SelfInformation),
    StreamUploadRequest = EncodeClientCommandType(ClientMessageCategory::StreamUpload)
};
Q_DECLARE_METATYPE(ClientCommandType)

constexpr ClientMessageCategory GetClientMessageCategory(ClientCommandType type)
{
    return static_cast<ClientMessageCategory>(static_cast<quint8>(type) >> 3);
}

constexpr quint8 GetClientMessageOperation(ClientCommandType type)
{
    return static_cast<quint8>(type) & 0x07;
}
constexpr quint32 MaxMessageBodySize = 256u * 1024u;
constexpr quint32 MaxFileChunkDataSize = 64u * 1024u;  //最大每次传输64KB

struct FileUploadResponse
{
    bool succeeded = false;
    quint64 transferId = 0;
};

struct StreamUploadResponse
{
    bool succeeded = false;
    quint64 fileId = 0;
    quint64 transferId = 0;
    quint16 port = 0;
    QByteArray token;
    QString errorMessage;
};
Q_DECLARE_METATYPE(StreamUploadResponse)

struct FileAvailableNotification
{
    quint64 transferId = 0;
    quint32 roomId = 0;
    QString senderAccount;
    QString senderNickname;
    QString fileName;
    quint64 fileSize = 0;
};

struct FileDownloadChunk
{
    quint64 transferId = 0;
    quint64 offset = 0;
    QByteArray data;
};
Q_DECLARE_METATYPE(FileDownloadChunk)

struct FileDownloadResponse
{
    bool succeeded = false;
    quint64 fileId = 0;
    quint64 transferId = 0;
    quint64 fileSize = 0;
    quint64 nextOffset = 0;
    QString fileName;
    QString errorMessage;
};
Q_DECLARE_METATYPE(FileDownloadResponse)

struct FileTransferStatus
{
    quint64 fileId = 0;
    quint64 transferId = 0;
    bool succeeded = false;
    quint64 nextOffset = 0;
    QString errorMessage;
};
Q_DECLARE_METATYPE(FileTransferStatus)

struct GroupChatMessage
{
    quint32 roomId = 0;
    QString senderAccount;
    QString senderNickname;
    QString text;
};
Q_DECLARE_METATYPE(GroupChatMessage)

struct ServerResponse
{
    ClientCommandType type = static_cast<ClientCommandType>(0);
    bool succeeded = false;
    UserProfile profile;
    GroupChatMessage groupChat;
    FileTransferStatus fileTransfer;
    FileDownloadResponse fileDownload;
    FileDownloadChunk fileDownloadChunk;
    StreamUploadResponse streamUpload;
};

enum class ResponseReadResult
{
    Incomplete,
    Complete,
    Invalid
};

ResponseReadResult TakeServerResponse(QByteArray& buffer,
    ServerResponse& response, QString& error);

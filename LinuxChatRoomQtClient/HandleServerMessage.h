#pragma once

#include "SelfInformation.h"
#include <QtCore/QByteArray>
#include <QtCore/QString>

constexpr quint16 MessageProtocolVersion = 2;
constexpr quint16 LoginMessageType = 0x0001;
constexpr quint16 GroupChatMessageType = 0x0002;
constexpr quint16 FileChunkMessageType = 0x0003;
constexpr quint16 CreateUserMessageType = 0x0004;
constexpr quint16 SelfInformationMessageType = 0x0005;
constexpr quint16 LoginResponseType = LoginMessageType;
constexpr quint16 GroupChatNotificationType = GroupChatMessageType;
constexpr quint16 CreateUserResponseType = CreateUserMessageType;
constexpr quint16 SelfInformationResponseType = SelfInformationMessageType;
constexpr quint32 MaxMessageBodySize = 256u * 1024u;
constexpr quint32 MaxFileChunkDataSize = 64u * 1024u;

// File-transfer data models; client-side parsing is not yet implemented.
struct FileUploadResponse
{
    bool succeeded = false;
    quint64 transferId = 0;
};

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

struct FileTransferStatus
{
    quint64 transferId = 0;
    bool succeeded = false;
    quint64 nextOffset = 0;
    QString errorMessage;
};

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
    quint16 type = 0;
    bool succeeded = false;
    UserProfile profile;
    GroupChatMessage groupChat;
};

enum class ResponseReadResult
{
    Incomplete,
    Complete,
    Invalid
};

ResponseReadResult TakeServerResponse(QByteArray& buffer,
    ServerResponse& response, QString& error);

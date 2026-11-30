#pragma once

#include "SelfInformation.h"
#include <QtCore/QByteArray>
#include <QtCore/QString>

constexpr quint16 CreateUserResponseType = 0x8004;
constexpr quint16 LoginResponseType = 0x8001;
constexpr quint16 SelfInformationResponseType = 0x8005;
constexpr quint16 GroupChatNotificationType = 0x8002;
constexpr quint32 MaxMessageBodySize = 256u * 1024u;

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

// Consume one complete frame and leave any following frames in the buffer.
// All integers are big endian; string lengths count UTF-8 bytes.
// 0x8005: result:u8; on success, room:u32, account:u16+bytes, nickname:u16+bytes.
// 0x8002: room:u32, account:u16+bytes, nickname:u16+bytes, text:u32+bytes.
ResponseReadResult TakeServerResponse(QByteArray& buffer,
    ServerResponse& response, QString& error);
QString HandleCreateUserResponse(bool succeeded);
QString HandleLoginResponse(bool succeeded);

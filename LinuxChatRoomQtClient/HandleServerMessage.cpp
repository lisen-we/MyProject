#include "HandleServerMessage.h"
#include "SendClientMessage.h"

#include <QtCore/QtEndian>
#include <QtCore/QTextCodec>

namespace
{
    class BodyReader
    {
    public:
        BodyReader(const char* bytes, int size) : bytes_(bytes), size_(size) {}

        bool Read16(quint16& value)
        {
            if (size_ - offset_ < 2) return false;
            value = qFromBigEndian<quint16>(reinterpret_cast<const uchar*>(bytes_ + offset_));
            offset_ += 2;
            return true;
        }

        bool Read32(quint32& value)
        {
            if (size_ - offset_ < 4) return false;
            value = qFromBigEndian<quint32>(reinterpret_cast<const uchar*>(bytes_ + offset_));
            offset_ += 4;
            return true;
        }

        bool ReadText(QString& value, quint32 length, quint32 maximum)
        {
            if (length == 0 || length > maximum || length > static_cast<quint32>(size_ - offset_))
                return false;
            QTextCodec::ConverterState state;
            value = QTextCodec::codecForName("UTF-8")->toUnicode(
                bytes_ + offset_, static_cast<int>(length), &state);
            offset_ += static_cast<int>(length);
            return !value.isEmpty() && state.invalidChars == 0 && state.remainingChars == 0;
        }

        bool ReadShortText(QString& value, quint16 maximum)
        {
            quint16 length = 0;
            return Read16(length) && ReadText(value, length, maximum);
        }

        bool AtEnd() const { return offset_ == size_; }

    private:
        const char* bytes_;
        int size_;
        int offset_ = 0;
    };

    bool ValidAccount(const QString& account)
    {
        if (account.isEmpty() || account.size() > 64) return false;
        for (QChar ch : account)
        {
            const ushort c = ch.unicode();
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-'))
                return false;
        }
        return true;
    }
}

ResponseReadResult TakeServerResponse(QByteArray& buffer,
    ServerResponse& response, QString& error)
{
    error.clear();
    constexpr int headerSize = 8;
    if (buffer.size() < headerSize)
        return ResponseReadResult::Incomplete;
    const auto* bytes = reinterpret_cast<const uchar*>(buffer.constData());
    const quint32 bodySize = qFromBigEndian<quint32>(bytes);
    const quint16 version = qFromBigEndian<quint16>(bytes + 4);
    const quint16 type = qFromBigEndian<quint16>(bytes + 6);
    const bool authResponse = type == CreateUserResponseType || type == LoginResponseType;
    if (version != MessageProtocolVersion || bodySize > MaxMessageBodySize ||
        (authResponse && bodySize != 1) ||
        (type == SelfInformationResponseType && bodySize < 1) ||
        (type == GroupChatNotificationType && bodySize < 12) ||
        (!authResponse && type != SelfInformationResponseType && type != GroupChatNotificationType))
    {
        error = QStringLiteral("服务器响应的版本、类型或长度不符合当前协议。");
        return ResponseReadResult::Invalid;
    }
    const int frameSize = headerSize + static_cast<int>(bodySize);
    if (buffer.size() < frameSize)
        return ResponseReadResult::Incomplete;

    ServerResponse parsed;
    parsed.type = type;
    bool valid = true;
    const char* body = buffer.constData() + headerSize;
    switch (type)
    {
    case GroupChatNotificationType:
    {
        BodyReader reader(body, static_cast<int>(bodySize));
        quint32 textLength = 0;
        valid = reader.Read32(parsed.groupChat.roomId) && parsed.groupChat.roomId != 0 &&
            reader.ReadShortText(parsed.groupChat.senderAccount, 64) &&
            ValidAccount(parsed.groupChat.senderAccount) &&
            reader.ReadShortText(parsed.groupChat.senderNickname, 128) &&
            reader.Read32(textLength) &&
            reader.ReadText(parsed.groupChat.text, textLength, MaxMessageBodySize) && reader.AtEnd();
        break;
    }
    case LoginResponseType:
    case CreateUserResponseType:
    {
        const unsigned char result = static_cast<unsigned char>(body[0]);
        parsed.succeeded = result == 1;
        valid = result <= 1 && bodySize == 1;
        break;
    }
    case SelfInformationResponseType:
    {
        const unsigned char result = static_cast<unsigned char>(body[0]);
        parsed.succeeded = result == 1;
        valid = result <= 1;
        if (parsed.succeeded)
        {
            BodyReader reader(body + 1, static_cast<int>(bodySize) - 1);
            valid = reader.Read32(parsed.profile.roomId) && parsed.profile.roomId != 0 &&
                reader.ReadShortText(parsed.profile.account, 64) && ValidAccount(parsed.profile.account) &&
                reader.ReadShortText(parsed.profile.nickname, 128) && reader.AtEnd();
        }
        else
            valid = valid && bodySize == 1;
        break;
    }
    default:
        valid = false;
        break;
    }
    if (!valid)
    {
        error = QStringLiteral("服务器消息的字段、长度或 UTF-8 编码无效。");
        return ResponseReadResult::Invalid;
    }
    response = parsed;
    buffer.remove(0, frameSize);
    return ResponseReadResult::Complete;
}

QString HandleCreateUserResponse(bool succeeded)
{
    return succeeded
        ? QStringLiteral("注册成功，请使用新账号登录。")
        : QStringLiteral("注册失败：账号可能已存在，或服务器暂时无法处理。");
}

QString HandleLoginResponse(bool succeeded)
{
    return succeeded
        ? QStringLiteral("登录成功，已连接聊天室服务器。")
        : QStringLiteral("登录失败：账号或密码不正确，或服务器暂时无法处理。");
}

void ClientConnection::ReadServerMessages()
{
    receiveBuffer_.append(socket_.readAll());
    while (!receiveBuffer_.isEmpty())
    {
        ServerResponse response;
        QString error;
        const ResponseReadResult result = TakeServerResponse(receiveBuffer_, response, error);
        if (result == ResponseReadResult::Incomplete)
            return;
        if (result == ResponseReadResult::Invalid)
        {
            FailConnection(error);
            return;
        }
        if (response.type == GroupChatNotificationType)
        {
            if (!IsAuthenticated())
            {
                FailConnection(QStringLiteral("尚未登录，却收到了群聊通知。"));
                return;
            }
            emit GroupChatReceived(response.groupChat);
            continue;
        }
        if (!requestSent_ || response.type != pendingRequest_)
        {
            FailConnection(QStringLiteral("收到了与当前请求不匹配的服务器响应。"));
            return;
        }
        const quint16 completedRequest = pendingRequest_;
        if (completedRequest == SelfInformationRequestType && response.succeeded &&
            response.profile.account != authenticatedAccount_)
        {
            FailConnection(QStringLiteral("服务器返回的个人资料与登录账号不一致。"));
            return;
        }
        ResetRequest();
        if (completedRequest == LoginRequestType)
        {
            authenticated_ = response.succeeded;
            authenticatedAccount_ = response.succeeded ? account_ : QString();
        }
        else if (completedRequest == SelfInformationRequestType)
        {
            profileReady_ = response.succeeded;
            if (response.succeeded)
            {
                profile_ = response.profile;
                emit SelfInformationReceived(profile_);
            }
        }
        emit StateChanged();
        emit StatusMessage(completedRequest == SelfInformationRequestType
            ? (response.succeeded ? QStringLiteral("个人资料已加载，可以开始聊天。")
                                  : QStringLiteral("个人资料查询失败，请重试。"))
            : completedRequest == CreateUserRequestType
            ? HandleCreateUserResponse(response.succeeded)
            : HandleLoginResponse(response.succeeded), !response.succeeded);
        emit RequestFinished(completedRequest, response.succeeded);
    }
}

#include "HandleServerMessage.h"
#include "SendClientMessage.h"

#include <QtCore/QtEndian>
#include <QtCore/QTextCodec>
#include <limits>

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

        bool Read64(quint64& value)
        {
            if (size_ - offset_ < 8) return false;
            value = qFromBigEndian<quint64>(reinterpret_cast<const uchar*>(bytes_ + offset_));
            offset_ += 8;
            return true;
        }

        bool ReadBytes(QByteArray& value, int length)
        {
            if (length < 0 || size_ - offset_ < length) return false;
            value = QByteArray(bytes_ + offset_, length);
            offset_ += length;
            return true;
        }

        bool ReadResult(bool& succeeded)
        {
            if (size_ - offset_ < 1) return false;
            const auto value = static_cast<unsigned char>(bytes_[offset_++]);
            succeeded = value == 1;
            return value <= 1;
        }

        bool ReadText(QString& value, quint32 length, quint32 maximum, bool allowEmpty = false)
        {
            if ((!allowEmpty && length == 0) || length > maximum || length > static_cast<quint32>(size_ - offset_))
                return false;
            if (length == 0)
            {
                value.clear();
                return true;
            }
            QTextCodec::ConverterState state;
            value = QTextCodec::codecForName("UTF-8")->toUnicode(
                bytes_ + offset_, static_cast<int>(length), &state);
            offset_ += static_cast<int>(length);
            return !value.isEmpty() && state.invalidChars == 0 && state.remainingChars == 0;
        }

        bool ReadShortText(QString& value, quint16 maximum, bool allowEmpty = false)
        {
            quint16 length = 0;
            return Read16(length) && ReadText(value, length, maximum, allowEmpty);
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

    bool IsFileTransferResultType(ClientCommandType type)
    {
        return type == ClientCommandType::FileUploadRequest || type == ClientCommandType::FileChunk ||
            type == ClientCommandType::FileUploadComplete || type == ClientCommandType::FileUploadCancel ||
            type == ClientCommandType::FileDownloadComplete;
    }

    bool ValidBodySize(ClientCommandType type, quint32 size)
    {
        if (IsFileTransferResultType(type)) return size >= 27;
        switch (type)
        {
        case ClientCommandType::LoginRequest:
        case ClientCommandType::CreateUserRequest:
            return size == 1;
        case ClientCommandType::SelfInformationRequest:
            return size >= 1;
        case ClientCommandType::GroupChatRequest:
            return size >= 12;
        case ClientCommandType::FileDownloadRequest:
            return size >= 37;
        case ClientCommandType::StreamUploadRequest:
            return size >= 37;
        case ClientCommandType::FileDownloadChunk:
            return size > 16 && size - 16 <= MaxFileChunkDataSize;
        default:
            return false;
        }
    }
}

ResponseReadResult TakeServerResponse(QByteArray& buffer,
    ServerResponse& response, QString& error)
{
    error.clear();
    constexpr int headerSize = MessageHeaderSize;
    if (buffer.size() < headerSize)
        return ResponseReadResult::Incomplete;
    const auto* bytes = reinterpret_cast<const uchar*>(buffer.constData());
    const quint32 bodySize = qFromBigEndian<quint32>(bytes);
    const quint16 version = qFromBigEndian<quint16>(bytes + 4);
    const ClientCommandType type = static_cast<ClientCommandType>(bytes[6]);
    if (version != MessageProtocolVersion || bodySize > MaxMessageBodySize ||
        !ValidBodySize(type, bodySize))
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
    case ClientCommandType::StreamUploadRequest:
    {
        BodyReader reader(body, static_cast<int>(bodySize));
        StreamUploadResponse& stream = parsed.streamUpload;
        valid = reader.ReadResult(stream.succeeded) && reader.Read64(stream.fileId) &&
            reader.Read64(stream.transferId) && reader.Read16(stream.port) &&
            reader.ReadBytes(stream.token, 16) && reader.ReadShortText(stream.errorMessage, 65535, true) && reader.AtEnd();
        if (valid && stream.succeeded)
            valid = stream.fileId != 0 && stream.transferId != 0 && stream.port != 0 && stream.errorMessage.isEmpty();
        parsed.succeeded = stream.succeeded;
        break;
    }
    case ClientCommandType::FileUploadRequest:
    case ClientCommandType::FileChunk:
    case ClientCommandType::FileUploadComplete:
    case ClientCommandType::FileUploadCancel:
    case ClientCommandType::FileDownloadComplete:
    {
        BodyReader reader(body, static_cast<int>(bodySize));
        FileTransferStatus& status = parsed.fileTransfer;
        valid = reader.ReadResult(status.succeeded) && reader.Read64(status.fileId) &&
            reader.Read64(status.transferId) && reader.Read64(status.nextOffset) &&
            reader.ReadShortText(status.errorMessage, 65535, true) && reader.AtEnd();
        if (valid && status.succeeded)
            valid = status.fileId != 0 && status.transferId != 0 && status.errorMessage.isEmpty();
        parsed.succeeded = status.succeeded;
        break;
    }
    case ClientCommandType::FileDownloadRequest:
    {
        BodyReader reader(body, static_cast<int>(bodySize));
        FileDownloadResponse& download = parsed.fileDownload;
        valid = reader.ReadResult(download.succeeded) && reader.Read64(download.fileId) &&
            reader.Read64(download.transferId) && reader.Read64(download.fileSize) &&
            reader.Read64(download.nextOffset) && reader.ReadShortText(download.fileName, 255, true) &&
            reader.ReadShortText(download.errorMessage, 65535, true) && reader.AtEnd();
        if (valid && download.succeeded)
            valid = download.fileId != 0 && download.transferId != 0 && !download.fileName.isEmpty() &&
                download.nextOffset <= download.fileSize && download.errorMessage.isEmpty();
        parsed.succeeded = download.succeeded;
        break;
    }
    case ClientCommandType::FileDownloadChunk:
    {
        BodyReader reader(body, static_cast<int>(bodySize));
        FileDownloadChunk& chunk = parsed.fileDownloadChunk;
        valid = reader.Read64(chunk.transferId) && chunk.transferId != 0 && reader.Read64(chunk.offset);
        if (valid)
        {
            chunk.data = QByteArray(body + 16, static_cast<int>(bodySize) - 16);
            valid = chunk.offset <= std::numeric_limits<quint64>::max() - static_cast<quint64>(chunk.data.size());
        }
        break;
    }
    case ClientCommandType::GroupChatRequest:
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
    case ClientCommandType::LoginRequest:
    case ClientCommandType::CreateUserRequest:
    {
        const unsigned char result = static_cast<unsigned char>(body[0]);
        parsed.succeeded = result == 1;
        valid = result <= 1 && bodySize == 1;
        break;
    }
    case ClientCommandType::SelfInformationRequest:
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
        if (IsFileTransferResultType(response.type) || response.type == ClientCommandType::StreamUploadRequest || response.type == ClientCommandType::FileDownloadRequest ||
            response.type == ClientCommandType::FileDownloadChunk)
        {
            if (!IsAuthenticated())
            {
                FailConnection(QStringLiteral("尚未登录，却收到了文件传输消息。"));
                return;
            }
            // 文件消息通过独立信号分发，不消耗正在等待的认证或资料响应。
            if (response.type == ClientCommandType::StreamUploadRequest)
                emit StreamUploadResponseReceived(response.streamUpload);
            else if (response.type == ClientCommandType::FileDownloadRequest)
                emit FileDownloadResponseReceived(response.fileDownload);
            else if (response.type == ClientCommandType::FileDownloadChunk)
                emit FileDownloadChunkReceived(response.fileDownloadChunk);
            else
                emit FileTransferResultReceived(response.type, response.fileTransfer);
            continue;
        }
        if (response.type == ClientCommandType::GroupChatRequest)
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
        const ClientCommandType completedRequest = pendingRequest_;
        if (completedRequest == ClientCommandType::SelfInformationRequest && response.succeeded &&
            response.profile.account != authenticatedAccount_)
        {
            FailConnection(QStringLiteral("服务器返回的个人资料与登录账号不一致。"));
            return;
        }
        ResetRequest();
        if (completedRequest == ClientCommandType::LoginRequest)
        {
            authenticated_ = response.succeeded;
            authenticatedAccount_ = response.succeeded ? account_ : QString();
        }
        else if (completedRequest == ClientCommandType::SelfInformationRequest)
        {
            profileReady_ = response.succeeded;
            if (response.succeeded)
            {
                profile_ = response.profile;
                emit SelfInformationReceived(profile_);
            }
        }
        emit StateChanged();
        QString statusMessage;
        if (completedRequest == ClientCommandType::SelfInformationRequest)
            statusMessage = response.succeeded
                ? QStringLiteral("个人资料已加载，可以开始聊天。")
                : QStringLiteral("个人资料查询失败，请重试。");
        else if (completedRequest == ClientCommandType::CreateUserRequest)
            statusMessage = response.succeeded
                ? QStringLiteral("注册成功，请使用新账号登录。")
                : QStringLiteral("注册失败：账号可能已存在，或服务器暂时无法处理。");
        else
            statusMessage = response.succeeded
                ? QStringLiteral("登录成功，已连接聊天室服务器。")
                : QStringLiteral("登录失败：账号或密码不正确，或服务器暂时无法处理。");
        emit StatusMessage(statusMessage, !response.succeeded);
        emit RequestFinished(completedRequest, response.succeeded);
    }
}

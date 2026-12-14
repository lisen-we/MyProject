#include "SendClientMessage.h"

#include "HandleServerMessage.h"
#include <QtCore/QCoreApplication>
#include <QtCore/QDataStream>
#include <QtCore/QFileInfo>
#include <QtCore/QDir>
#include <QtCore/QRegularExpression>
#include <QtNetwork/QHostAddress>
#ifdef Q_OS_UNIX
#include <unistd.h>
#include <cerrno>
#endif

namespace
{
    QString ValidateInput(const QString& account, const QString& password,
        const QString& nickname, bool registering)
    {
        const QByteArray accountBytes = account.toUtf8();
        if (accountBytes.isEmpty() || accountBytes.size() > 64)
            return QStringLiteral("账号长度必须为 1–64 个字符。");
        for (char ch : accountBytes)
        {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
                return QStringLiteral("账号只能包含英文字母、数字、下划线和连字符。");
        }
        const int passwordSize = password.toUtf8().size();
        if (passwordSize < 8 || passwordSize > 1024)
            return QStringLiteral("密码的 UTF-8 长度必须为 8–1024 字节。");
        const int nicknameSize = nickname.toUtf8().size();
        if (registering && (nicknameSize == 0 || nicknameSize > 128))
            return QStringLiteral("昵称不能为空，且 UTF-8 长度不能超过 128 字节。");
        return QString();
    }

    void AppendField(QDataStream& stream, const QString& value)
    {
        const QByteArray bytes = value.toUtf8();
        stream << static_cast<quint16>(bytes.size());
        stream.writeRawData(bytes.constData(), bytes.size());
    }

    QByteArray BuildRequest(ClientCommandType type, const QString& account,
        const QString& password, const QString& nickname)
    {
        QByteArray body;
        QDataStream bodyStream(&body, QIODevice::WriteOnly);
        bodyStream.setByteOrder(QDataStream::BigEndian);
        AppendField(bodyStream, account);
        AppendField(bodyStream, password);
        if (type == ClientCommandType::CreateUserRequest)
            AppendField(bodyStream, nickname);
        QByteArray frame;
        QDataStream headerStream(&frame, QIODevice::WriteOnly);
        headerStream.setByteOrder(QDataStream::BigEndian);
        headerStream << static_cast<quint32>(body.size()) << MessageProtocolVersion << static_cast<quint8>(type);
        frame.append(body);
        return frame;
    }

    QByteArray WrapFrame(ClientCommandType type, const QByteArray& body)
    {
        QByteArray frame;
        QDataStream stream(&frame, QIODevice::WriteOnly);
        stream.setByteOrder(QDataStream::BigEndian);
        stream << static_cast<quint32>(body.size()) << MessageProtocolVersion << static_cast<quint8>(type);
        frame.append(body);
        return frame;
    }

    bool IsSafeDownloadFileName(const QString& name)
    {
        if (name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral("..") ||
            name.contains('/') || name.contains('\\') || name.contains(QChar(0))) return false;
        for (QChar ch : name)
            if (ch.unicode() < 32) return false;
#ifdef Q_OS_WIN
        if (name.endsWith('.') || name.endsWith(' ') || name.contains(QRegularExpression(QStringLiteral("[:*?\\\"<>|]"))))
            return false;
        const QString stem = name.section('.', 0, 0).toUpper();
        if (stem == QStringLiteral("CON") || stem == QStringLiteral("PRN") || stem == QStringLiteral("AUX") ||
            stem == QStringLiteral("NUL") || QRegularExpression(QStringLiteral("^(COM|LPT)[1-9]$")).match(stem).hasMatch())
            return false;
#endif
        return true;
    }
}

ClientConnection& ClientConnection::Instance()
{
    static ClientConnection* connection = new ClientConnection(QCoreApplication::instance());
    return *connection;
}

ClientConnection::ClientConnection(QObject* parent)
    : QObject(parent), socket_(this), connectTimer_(this), responseTimer_(this)
{
    qRegisterMetaType<ClientCommandType>();
    qRegisterMetaType<StreamUploadResponse>();
    qRegisterMetaType<UserProfile>();
    qRegisterMetaType<GroupChatMessage>();
    qRegisterMetaType<FileTransferStatus>();
    qRegisterMetaType<FileDownloadResponse>();
    qRegisterMetaType<FileDownloadChunk>();
    socket_.setReadBufferSize(MaxMessageBodySize + MessageHeaderSize);
    connectTimer_.setSingleShot(true);
    responseTimer_.setSingleShot(true);
    transferTimer_.setSingleShot(true);
    connect(&transferTimer_, &QTimer::timeout, this, [this]()
    {
        FailFileProtocol(QStringLiteral("文件传输超时，连接已关闭。"));
    });
    connect(this, &ClientConnection::FileTransferResultReceived, this, &ClientConnection::OnFileTransferResult);
    connect(this, &ClientConnection::StreamUploadResponseReceived, this, &ClientConnection::OnStreamUploadResponse);
    connect(this, &ClientConnection::FileDownloadResponseReceived, this, &ClientConnection::OnFileDownloadResponse);
    connect(this, &ClientConnection::FileDownloadChunkReceived, this, &ClientConnection::OnFileDownloadChunk);
    connect(&connectTimer_, &QTimer::timeout, this, [this]()
    {
        FailConnection(QStringLiteral("连接超时，请检查服务器地址、端口及网络。"));
    });
    connect(&responseTimer_, &QTimer::timeout, this, [this]()
    {
        // Close the connection so a late response cannot match a later request.
        FailConnection(QStringLiteral("等待服务器响应超时，连接已关闭，请重试。"));
    });
    connect(&socket_, &QTcpSocket::connected, this, [this]()
    {
        connectTimer_.stop();
        emit StateChanged();
        if (IsBusy())
            WritePendingRequest();
        else
            emit StatusMessage(QStringLiteral("已连接，可以登录或注册。"), false);
    });
    connect(&socket_, &QTcpSocket::disconnected, this, [this]()
    {
        if (closing_)
            return;
        const bool interrupted = IsBusy();
        connectTimer_.stop();
        ResetSession();
        receiveBuffer_.clear();
        emit StateChanged();
        emit StatusMessage(interrupted
            ? QStringLiteral("连接已断开，当前请求未完成，请重新连接后重试。")
            : QStringLiteral("与服务器的连接已断开。"), interrupted);
    });
    connect(&socket_, &QTcpSocket::stateChanged, this,
        [this](QAbstractSocket::SocketState state)
    {
        if (state == QAbstractSocket::UnconnectedState)
        {
            authenticated_ = false;
            profileReady_ = false;
        }
        emit StateChanged();
    });
    connect(&socket_, &QTcpSocket::readyRead, this, &ClientConnection::ReadServerMessages);
    connect(&socket_, &QTcpSocket::bytesWritten, this,
        [this](qint64) { WritePendingRequest(); });
    connect(&uploadSocket_, &QTcpSocket::connected, this, &ClientConnection::WriteUploadData);
    connect(&uploadSocket_, &QTcpSocket::bytesWritten, this, [this](qint64)
    {
        if (transferState_ == TransferState::UploadData)
        {
            transferTimer_.start(30000);
            WriteUploadData();
        }
    });
    connect(&uploadSocket_, &QTcpSocket::disconnected, this, [this]()
    {
        if (transferState_ == TransferState::UploadData)
            FailFileProtocol(QStringLiteral("文件数据连接意外断开。"));
    });
    connect(&uploadSocket_, static_cast<void (QAbstractSocket::*)(QAbstractSocket::SocketError)>(&QAbstractSocket::error),
        this, [this](QAbstractSocket::SocketError)
    {
        if (transferState_ == TransferState::UploadData)
            FailFileProtocol(QStringLiteral("文件数据连接失败：%1").arg(uploadSocket_.errorString()));
    });
    connect(&socket_,
        static_cast<void (QAbstractSocket::*)(QAbstractSocket::SocketError)>(&QAbstractSocket::error),
        this, [this](QAbstractSocket::SocketError error)
    {
        // disconnected() reports an orderly remote close, including pending work.
        if (error != QAbstractSocket::RemoteHostClosedError)
            FailConnection(QStringLiteral("TCP 连接失败：%1").arg(socket_.errorString()));
    });
}

bool ClientConnection::SetServer(const QString& host, quint16 port)
{
    const QString trimmedHost = host.trimmed();
    if (trimmedHost.isEmpty() || port == 0)
    {
        emit StatusMessage(QStringLiteral("请输入服务器地址和有效端口。"), true);
        return false;
    }
    if (host_ == trimmedHost && port_ == port)
        return true;
    if (IsBusy() || IsConnecting() || IsConnected())
    {
        emit StatusMessage(QStringLiteral("请先断开当前连接，再修改服务器地址。"), true);
        return false;
    }
    host_ = trimmedHost;
    port_ = port;
    return true;
}

void ClientConnection::SetUserInput(const QString& account,
    const QString& password, const QString& nickname)
{
    if (IsBusy())
        return;
    account_ = account;
    password_ = password;
    nickname_ = nickname;
}

bool ClientConnection::IsConnected() const
{
    return socket_.state() == QAbstractSocket::ConnectedState;
}

bool ClientConnection::IsConnecting() const
{
    return socket_.state() == QAbstractSocket::HostLookupState ||
        socket_.state() == QAbstractSocket::ConnectingState;
}

bool ClientConnection::IsBusy() const
{
    return pendingRequest_ != static_cast<ClientCommandType>(0);
}

bool ClientConnection::IsAuthenticated() const { return authenticated_; }
QString ClientConnection::AuthenticatedAccount() const { return authenticatedAccount_; }

void SendGetInfRequest()
{
    auto& connection = ClientConnection::Instance();
    if (!connection.IsConnected() || !connection.IsAuthenticated() || connection.IsBusy())
    {
        emit connection.StatusMessage(QStringLiteral("请先登录，并等待当前请求完成。"), true);
        return;
    }
    connection.profileReady_ = false;
    connection.pendingRequest_ = ClientCommandType::SelfInformationRequest;
    connection.pendingFrame_ = WrapFrame(ClientCommandType::SelfInformationRequest, QByteArray());
    connection.requestSent_ = false;
    emit connection.StateChanged();
    connection.WritePendingRequest();
}

bool SendGroupChatRequest(quint32 roomId, const QString& text)
{
    auto& connection = ClientConnection::Instance();
    if (!connection.IsConnected() || !connection.IsAuthenticated() || !connection.profileReady_ || connection.IsBusy() ||
        roomId == 0 || roomId != connection.profile_.roomId)
    {
        emit connection.StatusMessage(QStringLiteral("连接或个人资料尚未就绪，暂时无法发送。"), true);
        return false;
    }
    if (text.trimmed().isEmpty())
    {
        emit connection.StatusMessage(QStringLiteral("不能发送空白消息。"), true);
        return false;
    }
    const QByteArray bytes = text.toUtf8();
    const int notificationOverhead = 12 + connection.profile_.account.toUtf8().size() +
        connection.profile_.nickname.toUtf8().size();
    if (bytes.size() > static_cast<int>(MaxMessageBodySize) - notificationOverhead)
    {
        emit connection.StatusMessage(QStringLiteral("消息太长，加入发送者信息后不能超过 256 KiB。"), true);
        return false;
    }
    QByteArray body;
    QDataStream stream(&body, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::BigEndian);
    stream << roomId << static_cast<quint32>(bytes.size());
    body.append(bytes);
    const QByteArray frame = WrapFrame(ClientCommandType::GroupChatRequest, body);
    constexpr qint64 maxQueuedBytes = 4 * 1024 * 1024;
    if (connection.socket_.bytesToWrite() + connection.chatSendBuffer_.size() + frame.size() > maxQueuedBytes)
    {
        emit connection.StatusMessage(QStringLiteral("待发送消息较多，请稍后再试。"), true);
        return false;
    }
    connection.chatSendBuffer_.append(frame);
    connection.WritePendingRequest();
    return connection.IsConnected() && connection.IsAuthenticated();
}

void ClientConnection::ConnectToServer()
{
    if (IsConnected() || IsConnecting())
        return;
    if (host_.isEmpty() || port_ == 0)
    {
        ResetRequest();
        emit StateChanged();
        emit StatusMessage(QStringLiteral("请输入服务器地址和有效端口。"), true);
        return;
    }
    receiveBuffer_.clear();
    emit StatusMessage(QStringLiteral("正在连接 %1:%2…").arg(host_).arg(port_), false);
    connectTimer_.start(5000);
    socket_.connectToHost(host_, port_);
    emit StateChanged();
}

void ClientConnection::ResetRequest()
{
    responseTimer_.stop();
    pendingRequest_ = static_cast<ClientCommandType>(0);
    pendingFrame_.clear();
    requestSent_ = false;
    password_.clear();
}

void ClientConnection::ResetSession()
{
    if (IsFileTransferActive())
        FinishFileTransfer(false, QStringLiteral("连接已断开，文件传输中止。"));
    ResetRequest();
    authenticated_ = false;
    authenticatedAccount_.clear();
    profileReady_ = false;
    profile_ = UserProfile();
    chatSendBuffer_.clear();
}

bool ClientConnection::IsFileTransferActive() const
{
    return transferState_ != TransferState::Idle;
}

bool ClientConnection::QueueFileFrame(ClientCommandType type, const QByteArray& body)
{
    if (!IsConnected() || !IsAuthenticated()) return false;
    const QByteArray frame = WrapFrame(type, body);
    constexpr qint64 maxQueuedBytes = 4 * 1024 * 1024;
    if (socket_.bytesToWrite() + chatSendBuffer_.size() + frame.size() > maxQueuedBytes)
        return false;
    chatSendBuffer_.append(frame);
    WritePendingRequest();
    return IsConnected();
}

bool ClientConnection::StartFileUpload(const QString& path, quint32 roomId)
{
    if (!IsConnected() || !IsAuthenticated() || !profileReady_ || IsBusy() ||
        IsFileTransferActive() || roomId == 0 || roomId != profile_.roomId)
        return false;
    const QFileInfo info(path);
    const QByteArray name = info.fileName().toUtf8();
    if (!info.isFile() || name.isEmpty() || name.size() > 255 || name.contains('/') ||
        name.contains('\\') || name.contains('\0'))
        return false;
    uploadFile_.setFileName(path);
    if (!uploadFile_.open(QIODevice::ReadOnly)) return false;
    transferUpload_ = true;
    transferState_ = TransferState::UploadCreate;
    transferName_ = info.fileName();
    transferSize_ = static_cast<quint64>(uploadFile_.size());
    transferOffset_ = transferFileId_ = transferId_ = 0;
    cancelRequested_ = false;
    QByteArray body;
    QDataStream stream(&body, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::BigEndian);
    stream << roomId << transferSize_ << static_cast<quint16>(name.size());
    body.append(name);
    if (!QueueFileFrame(ClientCommandType::StreamUploadRequest, body))
    {
        FinishFileTransfer(false, QStringLiteral("无法发送上传申请。"));
        return false;
    }
    transferTimer_.start(30000);
    emit StateChanged();
    emit FileTransferProgress(0, transferSize_);
    return true;
}

bool ClientConnection::StartFileDownload(quint64 fileId, const QString& path)
{
    if (!IsConnected() || !IsAuthenticated() || !profileReady_ || IsBusy() ||
        IsFileTransferActive() || fileId == 0 || path.isEmpty()) return false;
    downloadFile_.setFileName(path);
    if (!downloadFile_.open(QIODevice::WriteOnly)) return false;
    downloadDirectory_.clear();
    return BeginFileDownload(fileId);
}

bool ClientConnection::StartFileDownloadToDirectory(quint64 fileId, const QString& directory)
{
    if (!IsConnected() || !IsAuthenticated() || !profileReady_ || IsBusy() ||
        IsFileTransferActive() || fileId == 0 || directory.isEmpty()) return false;
    const QDir dir(directory);
    if (!dir.exists() && !QDir().mkpath(dir.absolutePath())) return false;
    downloadDirectory_ = dir.absolutePath();
    return BeginFileDownload(fileId);
}

bool ClientConnection::BeginFileDownload(quint64 fileId)
{
    transferUpload_ = false;
    transferState_ = TransferState::DownloadRequest;
    transferFileId_ = fileId;
    transferName_.clear();
    transferId_ = transferSize_ = transferOffset_ = 0;
    cancelRequested_ = false;
    QByteArray body;
    QDataStream stream(&body, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::BigEndian);
    stream << fileId << quint64(0);
    if (!QueueFileFrame(ClientCommandType::FileDownloadRequest, body))
    {
        FinishFileTransfer(false, QStringLiteral("无法发送下载申请。"));
        return false;
    }
    transferTimer_.start(30000);
    emit StateChanged();
    return true;
}

bool ClientConnection::PrepareDefaultDownload(const QString& fileName)
{
    if (!IsSafeDownloadFileName(fileName)) return false;
    automaticDownloadFile_.reset(new QTemporaryFile(QDir(downloadDirectory_).filePath(QStringLiteral(".chat-download-XXXXXX"))));
    return automaticDownloadFile_->open();
}

bool ClientConnection::CommitDefaultDownload(QString& savedPath)
{
    if (!automaticDownloadFile_ || !automaticDownloadFile_->flush()) return false;
    automaticDownloadFile_->close();
    const QFileInfo nameInfo(transferName_);
    const QString base = nameInfo.completeBaseName();
    const QString suffix = nameInfo.suffix();
    for (int index = 0; index < 10000; ++index)
    {
        const QString name = index == 0 ? transferName_ :
            base + QStringLiteral(" (%1)").arg(index) + (suffix.isEmpty() ? QString() : QStringLiteral(".") + suffix);
        const QString candidate = QDir(downloadDirectory_).filePath(name);
#ifdef Q_OS_UNIX
        // link() publishes without replacing a file created concurrently.
        const QByteArray sourcePath = QFile::encodeName(automaticDownloadFile_->fileName());
        const QByteArray targetPath = QFile::encodeName(candidate);
        if (::link(sourcePath.constData(), targetPath.constData()) == 0)
        {
            savedPath = candidate;
            return true;
        }
        if (errno != EEXIST) return false;
#else
        if (automaticDownloadFile_->rename(candidate))
        {
            automaticDownloadFile_->setAutoRemove(false);
            savedPath = candidate;
            return true;
        }
        if (!QFileInfo(candidate).exists() && !QFileInfo(candidate).isSymLink()) return false;
#endif
    }
    return false;
}

void ClientConnection::FinishFileTransfer(bool succeeded, const QString& message)
{
    if (!IsFileTransferActive()) return;
    transferTimer_.stop();
    transferState_ = TransferState::Idle;
    uploadSocket_.abort();
    uploadPending_.clear();
    uploadHeaderPending_ = false;
    uploadFile_.close();
    if (downloadFile_.isOpen())
    {
        downloadFile_.cancelWriting();
        downloadFile_.commit(); // Discard and close the temporary file before another transfer.
    }
    if (!downloadDirectory_.isEmpty())
    {
        automaticDownloadFile_.reset();
        downloadDirectory_.clear();
    }
    const bool upload = transferUpload_;
    const quint64 fileId = transferFileId_;
    const QString name = transferName_;
    cancelRequested_ = false;
    emit StateChanged();
    emit FileTransferFinished(succeeded, upload, fileId, name, message);
}

void ClientConnection::FailFileProtocol(const QString& message)
{
    FinishFileTransfer(false, message);
    FailConnection(message);
}

void ClientConnection::CancelFileTransfer()
{
    if (!IsFileTransferActive() || transferState_ == TransferState::Cancel) return;
    cancelRequested_ = true;
    if (transferState_ == TransferState::UploadCreate || transferState_ == TransferState::DownloadRequest) return;
    SendFileCancel();
}

void ClientConnection::SendFileCancel()
{
    QByteArray body;
    QDataStream stream(&body, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::BigEndian);
    stream << transferId_;
    transferState_ = TransferState::Cancel;
    if (!QueueFileFrame(ClientCommandType::FileUploadCancel, body))
    {
        FailFileProtocol(QStringLiteral("无法发送取消请求。"));
        return;
    }
    transferTimer_.start(30000);
}

void ClientConnection::OnStreamUploadResponse(const StreamUploadResponse& response)
{
    if (transferState_ != TransferState::UploadCreate) return;
    if (!response.succeeded)
    {
        FinishFileTransfer(false, response.errorMessage);
        return;
    }
    transferFileId_ = response.fileId;
    transferId_ = response.transferId;
    if (cancelRequested_) { SendFileCancel(); return; }
    uploadPending_.clear();
    QDataStream stream(&uploadPending_, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::BigEndian);
    stream << transferId_;
    uploadPending_.append(response.token);
    uploadHeaderPending_ = true;
    transferState_ = TransferState::UploadData;
    transferTimer_.start(30000);
    //使用QTCP socket的connectToHost方法连接服务器建立新的tcp连接，这个建立是异步的
    uploadSocket_.connectToHost(socket_.peerAddress(), response.port);
}

//当检测到tcp连接建立成功之后开始写入上传数据
void ClientConnection::WriteUploadData()
{
    if (transferState_ != TransferState::UploadData || uploadSocket_.state() != QAbstractSocket::ConnectedState) return;
    constexpr qint64 maxBuffered = 1024 * 1024;
    while (uploadSocket_.bytesToWrite() < maxBuffered)
    {
        if (uploadPending_.isEmpty() && transferOffset_ < transferSize_)
        {
            const qint64 requested = static_cast<qint64>(qMin<quint64>(64u * 1024u, transferSize_ - transferOffset_));
            uploadPending_ = uploadFile_.read(requested);
            if (uploadPending_.size() != requested)
            {
                FailFileProtocol(QStringLiteral("读取上传文件失败或文件已变化。"));
                return;
            }
            transferOffset_ += static_cast<quint64>(uploadPending_.size());
        }
        if (uploadPending_.isEmpty())
        {
            if (uploadSocket_.bytesToWrite() == 0)
            {
                transferState_ = TransferState::UploadComplete;
                transferTimer_.start(30000);
                uploadSocket_.disconnectFromHost();
            }
            return;
        }
        const qint64 accepted = uploadSocket_.write(uploadPending_);
        if (accepted < 0) { FailFileProtocol(QStringLiteral("文件数据发送失败。")); return; }
        if (accepted == 0) return;
        uploadPending_.remove(0, static_cast<int>(accepted));
        if (uploadHeaderPending_)
        {
            if (uploadPending_.isEmpty()) uploadHeaderPending_ = false;
        }
        else
            emit FileTransferProgress(transferOffset_ - static_cast<quint64>(uploadPending_.size()), transferSize_);
    }
}

void ClientConnection::OnFileTransferResult(ClientCommandType type, const FileTransferStatus& result)
{
    if (!IsFileTransferActive()) return;
    if (transferState_ == TransferState::Cancel && type == ClientCommandType::FileUploadCancel)
    {
        if (result.transferId != transferId_ || (result.fileId != 0 && result.fileId != transferFileId_))
        {
            FailFileProtocol(QStringLiteral("取消响应与当前任务不匹配。"));
            return;
        }
        FinishFileTransfer(false, result.succeeded ? QStringLiteral("文件传输已取消。") : result.errorMessage);
        return;
    }
    const bool expectedUpload = transferUpload_ &&
        (transferState_ == TransferState::UploadData || transferState_ == TransferState::UploadComplete) &&
        type == ClientCommandType::FileUploadComplete;
    const bool expectedDownload = !transferUpload_ && transferState_ == TransferState::DownloadData &&
        type == ClientCommandType::FileDownloadComplete;
    if (!expectedUpload && !expectedDownload) return;
    if (!result.succeeded)
    {
        FinishFileTransfer(false, result.errorMessage);
        return;
    }
    if (result.transferId != transferId_ || result.fileId != transferFileId_)
    {
        FailFileProtocol(QStringLiteral("文件响应与当前任务不匹配。"));
        return;
    }
    if (expectedUpload && (transferState_ != TransferState::UploadComplete || transferOffset_ != transferSize_))
    {
        FailFileProtocol(QStringLiteral("服务器在文件发送结束前返回了成功。"));
        return;
    }
    if (result.nextOffset != transferSize_ || (!transferUpload_ && transferOffset_ != transferSize_))
    {
        FailFileProtocol(QStringLiteral("文件传输结束偏移无效。"));
        return;
    }
    QString savedPath;
    if (!transferUpload_ && !(downloadDirectory_.isEmpty() ? downloadFile_.commit() : CommitDefaultDownload(savedPath)))
    {
        FinishFileTransfer(false, QStringLiteral("保存下载文件失败。"));
        return;
    }
    FinishFileTransfer(true, transferUpload_ ? QStringLiteral("上传完成。") :
        savedPath.isEmpty() ? QStringLiteral("下载完成。") : QStringLiteral("下载完成：%1").arg(QDir::toNativeSeparators(savedPath)));
}

void ClientConnection::OnFileDownloadResponse(const FileDownloadResponse& response)
{
    if (transferState_ != TransferState::DownloadRequest) return;
    if (!response.succeeded) { FinishFileTransfer(false, response.errorMessage); return; }
    if (response.fileId != transferFileId_ || response.nextOffset != 0)
    {
        FailFileProtocol(QStringLiteral("下载响应与当前任务不匹配。"));
        return;
    }
    transferId_ = response.transferId;
    transferSize_ = response.fileSize;
    transferName_ = response.fileName;
    transferState_ = TransferState::DownloadData;
    if (cancelRequested_)
    {
        CancelFileTransfer();
        return;
    }
    if (!downloadDirectory_.isEmpty() && !PrepareDefaultDownload(response.fileName))
    {
        FailFileProtocol(QStringLiteral("无法在下载目录创建文件，或服务器返回的文件名无效。"));
        return;
    }
    transferTimer_.start(30000);
    emit FileTransferProgress(0, transferSize_);
}

void ClientConnection::OnFileDownloadChunk(const FileDownloadChunk& chunk)
{
    if (transferState_ == TransferState::Cancel && !transferUpload_) return;
    if (transferState_ != TransferState::DownloadData || transferUpload_) return;
    if (chunk.transferId != transferId_ || chunk.offset != transferOffset_ ||
        static_cast<quint64>(chunk.data.size()) > transferSize_ - transferOffset_)
    {
        FailFileProtocol(QStringLiteral("下载分块的任务或偏移无效。"));
        return;
    }
    QIODevice& output = downloadDirectory_.isEmpty() ? static_cast<QIODevice&>(downloadFile_) :
        static_cast<QIODevice&>(*automaticDownloadFile_);
    if (output.write(chunk.data) != chunk.data.size())
    {
        FailFileProtocol(QStringLiteral("写入下载文件失败。"));
        return;
    }
    transferOffset_ += static_cast<quint64>(chunk.data.size());
    transferTimer_.start(30000);
    emit FileTransferProgress(transferOffset_, transferSize_);
}

void ClientConnection::DisconnectFromServer()
{
    closing_ = true;
    connectTimer_.stop();
    ResetSession();
    socket_.abort();
    receiveBuffer_.clear();
    closing_ = false;
    emit StateChanged();
    emit StatusMessage(QStringLiteral("连接已断开。"), false);
}

void ClientConnection::FailConnection(const QString& message)
{
    closing_ = true;
    connectTimer_.stop();
    ResetSession();
    socket_.abort();
    receiveBuffer_.clear();
    closing_ = false;
    emit StateChanged();
    emit StatusMessage(message, true);
}

void ClientConnection::SendRequest(ClientCommandType requestType)
{
    if (IsBusy())
    {
        emit StatusMessage(QStringLiteral("正在等待服务器响应，请勿重复提交。"), true);
        return;
    }
    const QString error = ValidateInput(account_, password_, nickname_,
        requestType == ClientCommandType::CreateUserRequest);
    if (!error.isEmpty())
    {
        password_.clear();
        emit StatusMessage(error, true);
        return;
    }
    pendingFrame_ = BuildRequest(requestType, account_, password_, nickname_);
    if (requestType == ClientCommandType::LoginRequest)
    {
        authenticated_ = false;
        authenticatedAccount_.clear();
        profileReady_ = false;
    }
    password_.clear();
    pendingRequest_ = requestType;
    requestSent_ = false;
    emit StateChanged();
    if (IsConnected())
        WritePendingRequest();
    else
        ConnectToServer();
}

void ClientConnection::WritePendingRequest()
{
    if (!IsConnected())
        return;
    // Finish queued chat bytes before starting a control frame; never interleave frames.
    if (!chatSendBuffer_.isEmpty())
    {
        const qint64 accepted = socket_.write(chatSendBuffer_);
        if (accepted < 0)
        {
            FailConnection(QStringLiteral("消息发送失败：%1").arg(socket_.errorString()));
            return;
        }
        chatSendBuffer_.remove(0, static_cast<int>(accepted));
        if (!chatSendBuffer_.isEmpty()) return;
    }
    if (IsBusy() && !requestSent_)
    {
        if (!responseTimer_.isActive())
            responseTimer_.start(10000);
        const qint64 accepted = socket_.write(pendingFrame_);
        if (accepted < 0)
        {
            FailConnection(QStringLiteral("请求发送失败：%1").arg(socket_.errorString()));
            return;
        }
        pendingFrame_.remove(0, static_cast<int>(accepted));
        if (!pendingFrame_.isEmpty()) return;
        requestSent_ = true;
        emit StatusMessage(pendingRequest_ == ClientCommandType::SelfInformationRequest
            ? QStringLiteral("正在获取个人资料…")
            : pendingRequest_ == ClientCommandType::CreateUserRequest
                ? QStringLiteral("注册请求已发送，正在等待服务器响应…")
                : QStringLiteral("登录请求已发送，正在等待服务器响应…"), false);
    }
}

void SendCreateUserRequest()
{
    ClientConnection::Instance().SendRequest(ClientCommandType::CreateUserRequest);
}

void SendLoginRequest()
{
    ClientConnection::Instance().SendRequest(ClientCommandType::LoginRequest);
}

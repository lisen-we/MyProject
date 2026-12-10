#pragma once

#include "HandleServerMessage.h"
#include <QtCore/QByteArray>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtNetwork/QTcpSocket>

// File-transfer data models; fields must be serialized before transmission.
struct FileUploadRequest
{
    quint32 roomId = 0;
    QString fileName;
    quint64 fileSize = 0;
};

// The existing file-chunk body is transfer ID, byte offset, then raw bytes.
struct FileUploadChunk
{
    quint64 transferId = 0;
    quint64 offset = 0;
    QByteArray data;
};

struct FileUploadCompleteRequest
{
    quint64 transferId = 0;
};

struct FileDownloadRequest
{
    quint64 transferId = 0;
    quint64 offset = 0;
};

struct FileCancelRequest
{
    quint64 transferId = 0;
};

void SendCreateUserRequest();
void SendLoginRequest();
void SendGetInfRequest();
void SendFileUpLoadRequest();
void SendFileDownLoadRequest();
bool SendGroupChatRequest(quint32 roomId, const QString& text);

class ClientConnection final : public QObject
{
    Q_OBJECT

public:
    static ClientConnection& Instance();
    bool SetServer(const QString& host, quint16 port);
    void SetUserInput(const QString& account, const QString& password,
        const QString& nickname = QString());
    void ConnectToServer();
    void DisconnectFromServer();
    bool IsConnected() const;
    bool IsConnecting() const;
    bool IsBusy() const;
    bool IsAuthenticated() const;
    QString AuthenticatedAccount() const;

signals:
    void StateChanged();
    void StatusMessage(const QString& message, bool isError);
    void RequestFinished(ClientCommandType requestType, bool succeeded);
    void SelfInformationReceived(const UserProfile& profile);
    void GroupChatReceived(const GroupChatMessage& message);
    void FileTransferResultReceived(ClientCommandType type, const FileTransferStatus& result);
    void FileDownloadResponseReceived(const FileDownloadResponse& response);
    void FileDownloadChunkReceived(const FileDownloadChunk& chunk);

private:
    explicit ClientConnection(QObject* parent);
    friend void SendCreateUserRequest();
    friend void SendLoginRequest();
    friend void SendGetInfRequest();
    friend bool SendGroupChatRequest(quint32 roomId, const QString& text);
    void SendRequest(ClientCommandType requestType);
    void WritePendingRequest();
    void ReadServerMessages();
    void ResetRequest();
    void FailConnection(const QString& message);
    void ResetSession();

    QTcpSocket socket_;
    QTimer connectTimer_;
    QTimer responseTimer_;
    QString host_;
    quint16 port_ = 0;
    QString account_;
    QString password_;
    QString nickname_;
    QByteArray receiveBuffer_;
    QByteArray pendingFrame_;
    ClientCommandType pendingRequest_ = static_cast<ClientCommandType>(0);
    bool requestSent_ = false;
    bool closing_ = false;
    bool authenticated_ = false;
    bool profileReady_ = false;
    QString authenticatedAccount_;
    UserProfile profile_;
    QByteArray chatSendBuffer_;
};

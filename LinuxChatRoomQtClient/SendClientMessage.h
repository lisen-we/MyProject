#pragma once

#include "HandleServerMessage.h"
#include <QtCore/QByteArray>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtNetwork/QTcpSocket>

constexpr quint16 LoginRequestType = LoginMessageType;
constexpr quint16 CreateUserRequestType = CreateUserMessageType;
constexpr quint16 SelfInformationRequestType = SelfInformationMessageType;
constexpr quint16 GroupChatRequestType = GroupChatMessageType;

// These entry points use the input stored in the application's TCP connection.
void SendCreateUserRequest();
void SendLoginRequest();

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
    // 0x0005 has an empty body and uses this connection's authenticated session.
    void RequestSelfInformation();
    // 0x0002 body: room:u32, text length:u32, UTF-8 text. No response is expected.
    bool SendGroupChatRequest(quint32 roomId, const QString& text);

signals:
    void StateChanged();
    void StatusMessage(const QString& message, bool isError);
    void RequestFinished(quint16 requestType, bool succeeded);
    void SelfInformationReceived(const UserProfile& profile);
    void GroupChatReceived(const GroupChatMessage& message);

private:
    explicit ClientConnection(QObject* parent);
    friend void SendCreateUserRequest();
    friend void SendLoginRequest();
    void SendRequest(quint16 requestType);
    void WritePendingRequest();
    void ReadServerMessages();
    void ResetRequest();
    void FailConnection(const QString& message);
    void ResetSession();

    QTcpSocket socket_;
    QTimer connectTimer_;
    QTimer responseTimer_;
    QString host_ = QStringLiteral("127.0.0.1");
    quint16 port_ = 9527;
    QString account_;
    QString password_;
    QString nickname_;
    QByteArray receiveBuffer_;
    QByteArray pendingFrame_;
    quint16 pendingRequest_ = 0;
    bool requestSent_ = false;
    bool closing_ = false;
    bool authenticated_ = false;
    bool profileReady_ = false;
    QString authenticatedAccount_;
    UserProfile profile_;
    QByteArray chatSendBuffer_;
};

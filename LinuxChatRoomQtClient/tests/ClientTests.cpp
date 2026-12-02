#include "SendClientMessage.h"
#include "ChatRoomMainWindow.h"
#include "LoginPage.h"
#include "HandleServerMessage.h"
#include "SelfInformation.h"
#include <QtCore/QElapsedTimer>
#include <QtCore/QScopedPointer>
#include <QtGui/QInputMethodEvent>
#include <QtGui/QTextCursor>
#include <QtNetwork/QTcpServer>
#include <QtTest/QtTest>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QTabWidget>
#include <QtWidgets/QTextEdit>
#include <functional>

namespace
{
    bool WaitUntil(const std::function<bool()>& condition, int timeout = 3000)
    {
        QElapsedTimer timer;
        timer.start();
        while (!condition() && timer.elapsed() < timeout) QTest::qWait(10);
        return condition();
    }

    void Put16(QByteArray& bytes, quint16 value)
    {
        bytes.append(static_cast<char>(value >> 8));
        bytes.append(static_cast<char>(value));
    }

    void Put32(QByteArray& bytes, quint32 value)
    {
        for (int shift = 24; shift >= 0; shift -= 8)
            bytes.append(static_cast<char>(value >> shift));
    }

    void PutText(QByteArray& bytes, const QString& text)
    {
        const QByteArray utf8 = text.toUtf8();
        Put16(bytes, static_cast<quint16>(utf8.size()));
        bytes.append(utf8);
    }

    QByteArray Frame(quint16 type, const QByteArray& body)
    {
        QByteArray result;
        Put32(result, static_cast<quint32>(body.size()));
        Put16(result, MessageProtocolVersion);
        Put16(result, type);
        return result + body;
    }

    QByteArray ProfileFrame(const QString& account = QStringLiteral("alice"),
        const QString& nickname = QStringLiteral("爱丽丝"), quint32 room = 1)
    {
        QByteArray body(1, '\1');
        Put32(body, room);
        PutText(body, account);
        PutText(body, nickname);
        return Frame(SelfInformationMessageType, body);
    }

    QByteArray ChatFrame(const QString& text, quint32 room = 1,
        const QString& account = QStringLiteral("bob"), const QString& nickname = QStringLiteral("小明"))
    {
        QByteArray body;
        Put32(body, room);
        PutText(body, account);
        PutText(body, nickname);
        Put32(body, static_cast<quint32>(text.toUtf8().size()));
        body.append(text.toUtf8());
        return Frame(GroupChatMessageType, body);
    }

    class MockServer
    {
    public:
        MockServer() { server.listen(QHostAddress::LocalHost, 0); }

        QByteArray Take(int size)
        {
            if (!peer || !WaitUntil([&]() { return peer->bytesAvailable() >= size; }))
                return QByteArray();
            return peer->read(size);
        }

        void Reply(const QByteArray& frame)
        {
            peer->write(frame);
            peer->flush();
        }

        bool Login()
        {
            auto& client = ClientConnection::Instance();
            if (!server.isListening() || !client.SetServer("127.0.0.1", server.serverPort())) return false;
            client.SetUserInput("alice", "pass1234");
            SendLoginRequest();
            if (!WaitUntil([&]() { return server.hasPendingConnections(); })) return false;
            peer.reset(server.nextPendingConnection());
            if (Take(25) != QByteArray::fromHex("00000011000200010005616c69636500087061737331323334"))
                return false;
            Reply(QByteArray::fromHex("000000010002000101"));
            return WaitUntil([&]() { return client.IsAuthenticated(); });
        }

        bool LoadProfile()
        {
            SelfInformation::Instance().Refresh();
            if (Take(8) != QByteArray::fromHex("0000000000020005")) return false;
            Reply(ProfileFrame());
            return WaitUntil([]() { return SelfInformation::Instance().IsReady(); });
        }

        QTcpServer server;
        QScopedPointer<QTcpSocket> peer;
    };
}

class ClientTests final : public QObject
{
    Q_OBJECT

private slots:
    void cleanup()
    {
        ClientConnection::Instance().DisconnectFromServer();
        SelfInformation::Instance().Clear();
    }

    void unconfiguredServerRejectsConnectionAndLogin()
    {
        auto& client = ClientConnection::Instance();
        QSignalSpy messages(&client, &ClientConnection::StatusMessage);
        client.ConnectToServer();
        QVERIFY(!client.IsConnected());
        QVERIFY(!client.IsConnecting());
        QCOMPARE(messages.size(), 1);
        QVERIFY(messages.last().at(1).toBool());

        client.SetUserInput("alice", "pass1234");
        SendLoginRequest();
        QVERIFY(!client.IsBusy());
        QVERIFY(!client.IsConnected());
        QVERIFY(!client.IsConnecting());
        QCOMPARE(messages.size(), 2);
        QVERIFY(messages.last().at(1).toBool());
    }

    void fragmentedAndCoalescedResponses()
    {
        const QByteArray registration = QByteArray::fromHex("000000010002000401");
        const QByteArray login = QByteArray::fromHex("000000010002000100");
        ServerResponse response;
        QString error;
        for (int split = 0; split < registration.size(); ++split)
        {
            QByteArray buffer = registration.left(split);
            QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Incomplete);
            QCOMPARE(buffer, registration.left(split));
            buffer.append(registration.mid(split));
            buffer.append(login);
            QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
            QCOMPARE(response.type, CreateUserResponseType);
            QVERIFY(response.succeeded);
            QCOMPARE(buffer, login);
            QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
            QCOMPARE(response.type, LoginResponseType);
            QVERIFY(!response.succeeded);
            QVERIFY(buffer.isEmpty());
        }
    }

    void invalidResponse_data()
    {
        QTest::addColumn<QByteArray>("frame");
        QTest::newRow("old-version") << QByteArray::fromHex("000000010001000401");
        QTest::newRow("old-response-type") << QByteArray::fromHex("000000010002800401");
        QTest::newRow("length") << QByteArray::fromHex("ffffffff00020004");
        QTest::newRow("type") << QByteArray::fromHex("000000010002000901");
        QTest::newRow("result") << QByteArray::fromHex("000000010002000402");
    }

    void invalidResponse()
    {
        QFETCH(QByteArray, frame);
        ServerResponse response;
        QString error;
        QCOMPARE(TakeServerResponse(frame, response, error), ResponseReadResult::Invalid);
        QVERIFY(!error.isEmpty());
    }

    void registrationAndLoginThroughUi()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        LoginPage page;
        ChatRoomMainWindow chat;
        connect(&page, &LoginPage::LoginSucceeded, &chat, [&]()
        {
            chat.BeginSession();
            chat.show();
            page.hide();
            SelfInformation::Instance().Refresh();
        });
        connect(&chat, &ChatRoomMainWindow::ReturnToLoginRequested, &page, [&]()
        {
            ClientConnection::Instance().DisconnectFromServer();
            SelfInformation::Instance().Clear();
            chat.ClearSession();
            page.show();
            chat.hide();
        });
        page.show();
        auto* tabs = page.findChild<QTabWidget*>("authTabs");
        auto* port = page.findChild<QSpinBox*>("serverPort");
        auto* status = page.findChild<QLabel*>("requestStatus");
        auto* loginAccount = page.findChild<QLineEdit*>("loginAccount");
        auto* loginPassword = page.findChild<QLineEdit*>("loginPassword");
        auto* registerPassword = page.findChild<QLineEdit*>("registerPassword");
        if (qEnvironmentVariableIsSet("CHAT_CLIENT_PREVIEW"))
            QVERIFY(page.grab().save("login-preview.png"));
        port->setValue(server.serverPort());
        tabs->setCurrentIndex(1);
        if (qEnvironmentVariableIsSet("CHAT_CLIENT_PREVIEW"))
            QVERIFY(page.grab().save("register-preview.png"));
        page.findChild<QLineEdit*>("registerAccount")->setText("alice");
        page.findChild<QLineEdit*>("registerNickname")->setText(QStringLiteral("测试用户"));
        registerPassword->setText("pass1234");
        page.findChild<QLineEdit*>("confirmPassword")->setText("different");
        page.findChild<QPushButton*>("registerButton")->click();
        QVERIFY(status->text().contains(QStringLiteral("不一致")));
        QVERIFY(!ClientConnection::Instance().IsBusy());

        page.findChild<QLineEdit*>("confirmPassword")->setText("pass1234");
        page.findChild<QPushButton*>("registerButton")->click();
        QVERIFY(!tabs->isEnabled());
        QTRY_VERIFY(server.hasPendingConnections());
        QScopedPointer<QTcpSocket> peer(server.nextPendingConnection());
        QByteArray received;
        connect(peer.data(), &QTcpSocket::readyRead, &page,
            [&]() { received.append(peer->readAll()); });
        received.append(peer->readAll());
        const QByteArray expectedRegistration = QByteArray::fromHex(
            "0000001f000200040005616c69636500087061737331323334000ce6b58be8af95e794a8e688b7");
        QTRY_COMPARE(received, expectedRegistration);
        SendCreateUserRequest();
        QTest::qWait(25);
        QCOMPARE(received, expectedRegistration);

        // Deliberately split the header and body across separate TCP writes.
        peer->write(QByteArray::fromHex("0000000100"));
        peer->flush();
        QTest::qWait(25);
        QVERIFY(ClientConnection::Instance().IsBusy());
        peer->write(QByteArray::fromHex("02000401"));
        peer->flush();
        QTRY_VERIFY(!ClientConnection::Instance().IsBusy());
        QCOMPARE(tabs->currentIndex(), 0);
        QCOMPARE(loginAccount->text(), QStringLiteral("alice"));
        QVERIFY(registerPassword->text().isEmpty());

        received.clear();
        loginPassword->setText("wrong123");
        page.findChild<QPushButton*>("loginButton")->click();
        QTRY_COMPARE(received, QByteArray::fromHex(
            "00000011000200010005616c696365000877726f6e67313233"));
        peer->write(QByteArray::fromHex("000000010002000100"));
        peer->flush();
        QTRY_VERIFY(!ClientConnection::Instance().IsBusy());
        QVERIFY(status->text().contains(QStringLiteral("登录失败")));
        QVERIFY(tabs->isVisible());

        received.clear();
        loginPassword->setText("pass1234");
        page.findChild<QPushButton*>("loginButton")->click();
        QTRY_COMPARE(received, QByteArray::fromHex(
            "00000011000200010005616c69636500087061737331323334"));
        peer->write(QByteArray::fromHex("000000010002000101"));
        peer->flush();
        QTRY_VERIFY(chat.isVisible());
        QVERIFY(!page.isVisible());
        QTRY_VERIFY(received.endsWith(QByteArray::fromHex("0000000000020005")));
        QVERIFY(!chat.findChild<QPushButton*>("sendButton")->isEnabled());
        peer->write(ProfileFrame());
        peer->flush();
        QTRY_VERIFY(SelfInformation::Instance().IsReady());
        if (qEnvironmentVariableIsSet("CHAT_CLIENT_PREVIEW"))
            QVERIFY(chat.grab().save("chat-empty-preview.png"));
        QCOMPARE(chat.findChild<QLabel*>("selfNickname")->text(), QStringLiteral("爱丽丝"));
        QVERIFY(loginPassword->text().isEmpty());
        QVERIFY(ClientConnection::Instance().IsConnected());
        chat.findChild<QPushButton*>("logoutButton")->click();
        QVERIFY(!ClientConnection::Instance().IsConnected());
        QVERIFY(!chat.isVisible());
        QVERIFY(!SelfInformation::Instance().IsReady());
        QVERIFY(tabs->isVisible());
        QVERIFY(port->isEnabled());
    }

    void profileAndChatFrameBoundaries()
    {
        const QByteArray profile = ProfileFrame();
        QCOMPARE(profile, QByteArray::fromHex(
            "000000170002000501000000010005616c6963650009e788b1e4b8bde4b89d"));
        const QString text = QStringLiteral("<b>你好</b>\n下一行");
        const QByteArray chat = ChatFrame(text);
        for (const QByteArray& frame : {profile, chat})
        {
            for (int split = 0; split < frame.size(); ++split)
            {
                QByteArray buffer = frame.left(split);
                ServerResponse response;
                QString error;
                QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Incomplete);
                QCOMPARE(buffer, frame.left(split));
                buffer.append(frame.mid(split));
                QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
                QVERIFY(buffer.isEmpty());
            }
        }
        QByteArray buffer = profile + chat;
        ServerResponse response;
        QString error;
        QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
        QCOMPARE(response.profile.account, QStringLiteral("alice"));
        QCOMPARE(response.profile.nickname, QStringLiteral("爱丽丝"));
        QCOMPARE(response.profile.roomId, quint32(1));
        QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
        QCOMPARE(response.groupChat.senderAccount, QStringLiteral("bob"));
        QCOMPARE(response.groupChat.senderNickname, QStringLiteral("小明"));
        QCOMPARE(response.groupChat.text, text);
        QVERIFY(buffer.isEmpty());
    }

    void malformedProfileAndChat_data()
    {
        QTest::addColumn<QByteArray>("frame");
        QTest::newRow("profile-failure-trailing") << Frame(SelfInformationMessageType, QByteArray::fromHex("0001"));
        QTest::newRow("profile-invalid-result") << Frame(SelfInformationMessageType, QByteArray(1, '\2'));
        QTest::newRow("profile-room-zero") << ProfileFrame("alice", "Alice", 0);
        QTest::newRow("profile-invalid-account") << ProfileFrame("bad account", "Alice");
        QTest::newRow("profile-nickname-length") << ProfileFrame("alice", QString(129, 'x'));
        QByteArray frame = ProfileFrame();
        frame[frame.size() - 1] = char(0xff);
        QTest::newRow("profile-invalid-utf8") << frame;
        frame = ProfileFrame();
        frame[13] = char(0x7f);
        QTest::newRow("profile-field-overflow") << frame;
        QTest::newRow("chat-empty") << ChatFrame(QString());
        QTest::newRow("chat-room-zero") << ChatFrame("hello", 0);
        frame = ChatFrame("hello");
        frame[frame.size() - 1] = char(0xff);
        QTest::newRow("chat-invalid-utf8") << frame;
        QByteArray body = ChatFrame("hello").mid(8);
        body.append('x');
        QTest::newRow("chat-trailing-data") << Frame(GroupChatMessageType, body);
        QTest::newRow("chat-old-without-nickname") << Frame(GroupChatMessageType,
            QByteArray::fromHex("000000010003626f62000000026869"));
    }

    void malformedProfileAndChat()
    {
        QFETCH(QByteArray, frame);
        ServerResponse response;
        QString error;
        QCOMPARE(TakeServerResponse(frame, response, error), ResponseReadResult::Invalid);
        QVERIFY(!error.isEmpty());
    }

    void chatUiAndUnsolicitedMessages()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        ChatRoomMainWindow chat;
        chat.BeginSession();
        chat.show();
        auto* list = chat.findChild<QListWidget*>("messageList");
        auto* editor = chat.findChild<QPlainTextEdit*>("messageEdit");
        auto* send = chat.findChild<QPushButton*>("sendButton");
        QVERIFY(!send->isEnabled());
        QVERIFY(!QPixmap(SelfInformation::AvatarResource()).isNull());
        SelfInformation::Instance().Refresh();
        QCOMPARE(mock.Take(8), QByteArray::fromHex("0000000000020005"));
        mock.Reply(ChatFrame(QStringLiteral("资料加载前的消息")) + ChatFrame("other room", 2) +
            ProfileFrame() + ChatFrame(QStringLiteral("你好！\n欢迎加入聊天室。")));
        QTRY_COMPARE(list->count(), 2);
        QVERIFY(SelfInformation::Instance().IsReady());
        QCOMPARE(chat.findChild<QLabel*>("selfNickname")->text(), QStringLiteral("爱丽丝"));
        QCOMPARE(chat.findChild<QLabel*>("roomTitle")->text(), QStringLiteral("聊天室 ID：1"));
        auto* incoming = list->itemWidget(list->item(0));
        QVERIFY(!incoming->property("outgoing").toBool());
        QCOMPARE(incoming->findChild<QLabel*>("senderNickname")->text(), QStringLiteral("小明"));

        const QString text = QStringLiteral("<b>纯文本消息</b>\n这是第二行。");
        editor->setPlainText(text);
        QVERIFY(send->isEnabled());
        send->click();
        QByteArray body;
        Put32(body, 1);
        Put32(body, static_cast<quint32>(text.toUtf8().size()));
        body.append(text.toUtf8());
        const QByteArray expected = Frame(2, body);
        QCOMPARE(mock.Take(expected.size()), expected);
        QCOMPARE(list->count(), 3);
        QVERIFY(editor->toPlainText().isEmpty());
        auto* outgoing = list->itemWidget(list->item(2));
        QVERIFY(outgoing->property("outgoing").toBool());
        QCOMPARE(outgoing->findChild<QLabel*>("senderNickname")->text(), QStringLiteral("爱丽丝"));
        QCOMPARE(outgoing->findChild<QTextEdit*>("messageBody")->toPlainText(), text);
        QVERIFY(!ClientConnection::Instance().IsBusy());
        QTest::qWait(50);
        if (qEnvironmentVariableIsSet("CHAT_CLIENT_PREVIEW"))
            QVERIFY(chat.grab().save("chat-messages-preview.png"));

        mock.Reply(ChatFrame(QStringLiteral("长消息自动换行测试。 ").repeated(60)));
        QTRY_COMPARE(list->count(), 4);
        chat.resize(1200, 760);
        QTest::qWait(50);
        const int wideHeight = list->item(3)->sizeHint().height();
        const int wideWidth = list->viewport()->width();
        chat.resize(800, 650);
        QTest::qWait(50);
        QVERIFY2(list->item(3)->sizeHint().height() > wideHeight, qPrintable(
            QString("wide=%1x%2; narrow=%3x%4; window=%5")
                .arg(wideWidth).arg(wideHeight).arg(list->viewport()->width())
                .arg(list->item(3)->sizeHint().height()).arg(chat.width())));
        auto* longBody = list->itemWidget(list->item(3))->findChild<QTextEdit*>("messageBody");
        QCOMPARE(longBody->verticalScrollBar()->maximum(), 0);
        if (qEnvironmentVariableIsSet("CHAT_CLIENT_PREVIEW"))
            QVERIFY(chat.grab().save("chat-narrow-preview.png"));

        editor->setPlainText(QStringLiteral("第一行"));
        editor->moveCursor(QTextCursor::End);
        QTest::keyClick(editor, Qt::Key_Return, Qt::ShiftModifier);
        QCOMPARE(editor->toPlainText(), QStringLiteral("第一行\n"));
        QCOMPARE(list->count(), 4);
        QInputMethodEvent preedit(QStringLiteral("拼"), QList<QInputMethodEvent::Attribute>());
        QCoreApplication::sendEvent(editor, &preedit);
        QTest::keyClick(editor, Qt::Key_Return);
        QCOMPARE(list->count(), 4);
        QInputMethodEvent commit;
        commit.setCommitString(QStringLiteral("拼"));
        QCoreApplication::sendEvent(editor, &commit);
        editor->setPlainText(QStringLiteral("确认消息"));
        QTest::keyClick(editor, Qt::Key_Return);
        QCOMPARE(list->count(), 5);
        QVERIFY(editor->toPlainText().isEmpty());
    }

    void profileFailureAndRetry()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        ChatRoomMainWindow chat;
        chat.BeginSession();
        chat.show();
        auto* editor = chat.findChild<QPlainTextEdit*>("messageEdit");
        auto* send = chat.findChild<QPushButton*>("sendButton");
        auto* retry = chat.findChild<QPushButton*>("retryProfileButton");
        SelfInformation::Instance().Refresh();
        QCOMPARE(mock.Take(8), QByteArray::fromHex("0000000000020005"));
        mock.Reply(Frame(SelfInformationMessageType, QByteArray(1, '\0')));
        QTRY_VERIFY(!SelfInformation::Instance().IsLoading());
        QVERIFY(!SelfInformation::Instance().IsReady());
        QVERIFY(retry->isVisible());
        QVERIFY(retry->isEnabled());
        editor->setPlainText(QStringLiteral("保留草稿"));
        QVERIFY(!send->isEnabled());
        QTest::keyClick(editor, Qt::Key_Return);
        QCOMPARE(editor->toPlainText(), QStringLiteral("保留草稿"));
        retry->click();
        QCOMPARE(mock.Take(8), QByteArray::fromHex("0000000000020005"));
        mock.Reply(ProfileFrame());
        QTRY_VERIFY(SelfInformation::Instance().IsReady());
        QVERIFY(send->isEnabled());
        QVERIFY(!retry->isVisible());
    }

    void rapidMessagesPreserveOrderWithoutAcknowledgements()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QByteArray expected;
        for (int index = 0; index < 100; ++index)
        {
            const QString text = QStringLiteral("消息 %1").arg(index);
            QByteArray body;
            Put32(body, 1);
            Put32(body, static_cast<quint32>(text.toUtf8().size()));
            body.append(text.toUtf8());
            expected.append(Frame(2, body));
            QVERIFY(SendGroupChatRequest(1, text));
        }
        QCOMPARE(mock.Take(expected.size()), expected);
        QVERIFY(!ClientConnection::Instance().IsBusy());
        QVERIFY(ClientConnection::Instance().IsConnected());
    }

    void failedSendPreservesDraftAndDisconnectPreservesHistory()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        ChatRoomMainWindow chat;
        chat.BeginSession();
        chat.show();
        QVERIFY(mock.LoadProfile());
        auto* editor = chat.findChild<QPlainTextEdit*>("messageEdit");
        auto* send = chat.findChild<QPushButton*>("sendButton");
        auto* list = chat.findChild<QListWidget*>("messageList");
        const QString tooLong(static_cast<int>(MaxMessageBodySize), QChar('x'));
        editor->setPlainText(tooLong);
        send->click();
        QCOMPARE(editor->toPlainText(), tooLong);
        QCOMPARE(list->count(), 0);
        QVERIFY(chat.findChild<QLabel*>("noticeLabel")->text().contains(QStringLiteral("太长")));
        editor->setPlainText(QStringLiteral("未发送的草稿"));
        mock.Reply(ChatFrame(QStringLiteral("保留这条记录")));
        QTRY_COMPARE(list->count(), 1);
        mock.peer->abort();
        QTRY_VERIFY(!ClientConnection::Instance().IsConnected());
        QVERIFY(chat.isVisible());
        QCOMPARE(list->count(), 1);
        QCOMPARE(editor->toPlainText(), QStringLiteral("未发送的草稿"));
        QVERIFY(!send->isEnabled());
        QSignalSpy returnRequested(&chat, &ChatRoomMainWindow::ReturnToLoginRequested);
        chat.findChild<QPushButton*>("logoutButton")->click();
        QCOMPARE(returnRequested.size(), 1);
    }

    void mismatchedPersonalInformationClosesConnection()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        SelfInformation::Instance().Refresh();
        QCOMPARE(mock.Take(8), QByteArray::fromHex("0000000000020005"));
        mock.Reply(ProfileFrame("someone_else"));
        QTRY_VERIFY(!ClientConnection::Instance().IsConnected());
        QVERIFY(!SelfInformation::Instance().IsReady());
    }

    void personalInformationTimeoutLeavesChatOpen()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        ChatRoomMainWindow chat;
        chat.BeginSession();
        chat.show();
        SelfInformation::Instance().Refresh();
        QCOMPARE(mock.Take(8), QByteArray::fromHex("0000000000020005"));
        QVERIFY(WaitUntil([]() { return !ClientConnection::Instance().IsConnected(); }, 13000));
        QVERIFY(chat.isVisible());
        QVERIFY(!SelfInformation::Instance().IsLoading());
        QVERIFY(!SelfInformation::Instance().IsReady());
        QVERIFY(!chat.findChild<QPushButton*>("sendButton")->isEnabled());
        QVERIFY(chat.findChild<QLabel*>("noticeLabel")->text().contains(QStringLiteral("超时")));
    }

    void invalidInput_data()
    {
        QTest::addColumn<QString>("account");
        QTest::addColumn<QString>("password");
        QTest::addColumn<QString>("nickname");
        QTest::newRow("empty-account") << QString() << QString("pass1234") << QString("tester");
        QTest::newRow("account-characters") << QString("bad account") << QString("pass1234") << QString("tester");
        QTest::newRow("short-password") << QString("alice") << QString("1234567") << QString("tester");
        QTest::newRow("long-password") << QString("alice") << QString(1025, QChar('x')) << QString("tester");
        QTest::newRow("empty-nickname") << QString("alice") << QString("pass1234") << QString();
        QTest::newRow("utf8-nickname-length") << QString("alice") << QString("pass1234") << QString(43, QChar(0x4e2d));
    }

    void invalidInput()
    {
        QFETCH(QString, account);
        QFETCH(QString, password);
        QFETCH(QString, nickname);
        auto& client = ClientConnection::Instance();
        QSignalSpy messages(&client, &ClientConnection::StatusMessage);
        client.SetUserInput(account, password, nickname);
        SendCreateUserRequest();
        QVERIFY(!client.IsBusy());
        QVERIFY(!client.IsConnected());
        QCOMPARE(messages.size(), 1);
        QVERIFY(messages.last().at(1).toBool());
    }

    void utf8LoginAndMismatchedResponse()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        auto& client = ClientConnection::Instance();
        QVERIFY(client.SetServer("127.0.0.1", server.serverPort()));
        client.SetUserInput("test", QStringLiteral("密码1234"));
        SendLoginRequest();
        QTRY_VERIFY(server.hasPendingConnections());
        QScopedPointer<QTcpSocket> peer(server.nextPendingConnection());
        QTRY_VERIFY(peer->bytesAvailable() > 0);
        QCOMPARE(peer->readAll(), QByteArray::fromHex(
            "0000001200020001000474657374000ae5af86e7a08131323334"));
        peer->write(QByteArray::fromHex("000000010002000401"));
        peer->flush();
        QTRY_VERIFY(!client.IsConnected());
        QVERIFY(!client.IsBusy());
    }

    void disconnectAndReconnect()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        auto& client = ClientConnection::Instance();
        QVERIFY(client.SetServer("127.0.0.1", server.serverPort()));
        client.SetUserInput("alice", "pass1234");
        SendLoginRequest();
        QTRY_VERIFY(server.hasPendingConnections());
        QScopedPointer<QTcpSocket> peer(server.nextPendingConnection());
        peer->abort();
        QTRY_VERIFY(!client.IsBusy());
        QVERIFY(!client.IsConnected());
        client.SetUserInput("alice", "pass1234");
        SendLoginRequest();
        QTRY_VERIFY(server.hasPendingConnections());
        peer.reset(server.nextPendingConnection());
        QTRY_VERIFY(peer->bytesAvailable() > 0);
        peer->readAll();
        peer->write(QByteArray::fromHex("000000010002000100"));
        peer->flush();
        QTRY_VERIFY(!client.IsBusy());
        QVERIFY(client.IsConnected());
    }

    void responseTimeout()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        auto& client = ClientConnection::Instance();
        QVERIFY(client.SetServer("127.0.0.1", server.serverPort()));
        QSignalSpy messages(&client, &ClientConnection::StatusMessage);
        client.SetUserInput("alice", "pass1234");
        SendLoginRequest();
        QTRY_VERIFY(server.hasPendingConnections());
        QScopedPointer<QTcpSocket> peer(server.nextPendingConnection());
        QVERIFY(WaitUntil([&]() { return !client.IsBusy(); }, 13000));
        QVERIFY(!client.IsBusy());
        QVERIFY(!client.IsConnected());
        QVERIFY(messages.last().at(0).toString().contains(QStringLiteral("超时")));
        QVERIFY(messages.last().at(1).toBool());
    }
};

QTEST_MAIN(ClientTests)
#include "ClientTests.moc"

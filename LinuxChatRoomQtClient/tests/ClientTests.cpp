#include "SendClientMessage.h"
#include "ChatRoomMainWindow.h"
#include "LoginPage.h"
#include "HandleServerMessage.h"
#include "SelfInformation.h"
#include <QtCore/QElapsedTimer>
#include <QtCore/QScopedPointer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtGui/QInputMethodEvent>
#include <QtGui/QClipboard>
#include <QtGui/QMouseEvent>
#include <QtGui/QTextCursor>
#include <QtNetwork/QTcpServer>
#include <QtTest/QtTest>
#include <QtWidgets/QLabel>
#include <QtWidgets/QApplication>
#include <QtWidgets/QInputDialog>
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

    void Put64(QByteArray& bytes, quint64 value)
    {
        for (int shift = 56; shift >= 0; shift -= 8)
            bytes.append(static_cast<char>(value >> shift));
    }

    void PutText(QByteArray& bytes, const QString& text)
    {
        const QByteArray utf8 = text.toUtf8();
        Put16(bytes, static_cast<quint16>(utf8.size()));
        bytes.append(utf8);
    }

    QByteArray Frame(ClientCommandType type, const QByteArray& body)
    {
        QByteArray result;
        Put32(result, static_cast<quint32>(body.size()));
        Put16(result, MessageProtocolVersion);
        result.append(static_cast<char>(type));
        return result + body;
    }

    QByteArray ProfileFrame(const QString& account = QStringLiteral("alice"),
        const QString& nickname = QStringLiteral("爱丽丝"), quint32 room = 1)
    {
        QByteArray body(1, '\1');
        Put32(body, room);
        PutText(body, account);
        PutText(body, nickname);
        return Frame(ClientCommandType::SelfInformationRequest, body);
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
        return Frame(ClientCommandType::GroupChatRequest, body);
    }

    QByteArray TransferBody(bool succeeded = true, quint64 fileId = 1001,
        quint64 transferId = 2001, quint64 offset = 3, const QString& error = QString())
    {
        QByteArray body(1, succeeded ? '\1' : '\0');
        Put64(body, fileId);
        Put64(body, transferId);
        Put64(body, offset);
        PutText(body, error);
        return body;
    }

    QByteArray DownloadBody(bool succeeded = true, quint64 size = 3, quint64 offset = 0,
        const QString& name = QStringLiteral("测试.bin"), const QString& error = QString())
    {
        QByteArray body(1, succeeded ? '\1' : '\0');
        Put64(body, succeeded ? 1001 : 0);
        Put64(body, succeeded ? 2001 : 0);
        Put64(body, size);
        Put64(body, offset);
        PutText(body, name);
        PutText(body, error);
        return body;
    }

    QByteArray StreamUploadBody(quint16 port)
    {
        QByteArray body(1, '\1');
        Put64(body, 1001);
        Put64(body, 2001);
        Put16(body, port);
        body.append(QByteArray(16, 't'));
        PutText(body, QString());
        return body;
    }

    QByteArray DownloadChunkFrame(quint64 transferId = 2001, quint64 offset = 0,
        const QByteArray& data = QByteArray::fromHex("00ff01"))
    {
        QByteArray body;
        Put64(body, transferId);
        Put64(body, offset);
        return Frame(ClientCommandType::FileDownloadChunk, body + data);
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
            if (Take(24) != QByteArray::fromHex("000000110003080005616c69636500087061737331323334"))
                return false;
            Reply(QByteArray::fromHex("0000000100030801"));
            return WaitUntil([&]() { return client.IsAuthenticated(); });
        }

        bool LoadProfile()
        {
            SelfInformation::Instance().Refresh();
            if (Take(MessageHeaderSize) != QByteArray::fromHex("00000000000328")) return false;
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
    void protocolEnumValuesMatchWireFormat()
    {
        const ClientCommandType types[] = {
            ClientCommandType::LoginRequest, ClientCommandType::GroupChatRequest,
            ClientCommandType::FileUploadComplete, ClientCommandType::FileUploadCancel,
            ClientCommandType::FileDownloadRequest, ClientCommandType::FileDownloadChunk,
            ClientCommandType::FileDownloadComplete, ClientCommandType::CreateUserRequest,
            ClientCommandType::SelfInformationRequest, ClientCommandType::StreamUploadRequest
        };
        const quint8 wireValues[] = {0x08, 0x10, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x28, 0x30};
        for (std::size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
        {
            QCOMPARE(static_cast<quint8>(types[i]), wireValues[i]);
            QCOMPARE(EncodeClientCommandType(GetClientMessageCategory(types[i]),
                GetClientMessageOperation(types[i])), wireValues[i]);
        }
    }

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

    void uploadFileThroughProtocol()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString path = temp.filePath(QStringLiteral("upload.bin"));
        QFile source(path);
        QVERIFY(source.open(QIODevice::WriteOnly));
        const QByteArray data(2 * 1024 * 1024 + 17, 'x');
        QCOMPARE(source.write(data), qint64(data.size()));
        source.close();
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        QVERIFY(client.StartFileUpload(path, 1));
        QByteArray create;
        Put32(create, 1);
        Put64(create, data.size());
        PutText(create, QStringLiteral("upload.bin"));
        const QByteArray request = Frame(ClientCommandType::StreamUploadRequest, create);
        QCOMPARE(mock.Take(request.size()), request);
        QTcpServer dataServer;
        QVERIFY(dataServer.listen(QHostAddress::LocalHost, 0));
        mock.Reply(Frame(ClientCommandType::StreamUploadRequest, StreamUploadBody(dataServer.serverPort())));
        QTRY_VERIFY(dataServer.hasPendingConnections());
        QScopedPointer<QTcpSocket> dataPeer(dataServer.nextPendingConnection());
        QByteArray received;
        connect(dataPeer.data(), &QTcpSocket::readyRead, &client, [&]() { received.append(dataPeer->readAll()); });
        received.append(dataPeer->readAll());
        QTRY_COMPARE(received.size(), data.size() + 24);
        QByteArray expected; Put64(expected, 2001); expected.append(QByteArray(16, 't')); expected.append(data);
        QCOMPARE(received, expected);
        QTRY_COMPARE(dataPeer->state(), QAbstractSocket::UnconnectedState);
        QVERIFY(finished.isEmpty());
        mock.Reply(Frame(ClientCommandType::FileUploadComplete, TransferBody(true, 1001, 2001, data.size())));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.at(0).at(0).toBool());
        QCOMPARE(finished.at(0).at(2).toULongLong(), quint64(1001));
        QVERIFY(!client.IsFileTransferActive());
    }

    void downloadFileThroughProtocol()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString path = temp.filePath(QStringLiteral("download.bin"));
        QFile target(path);
        QVERIFY(target.open(QIODevice::WriteOnly));
        QCOMPARE(target.write("old"), qint64(3));
        target.close();
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        QVERIFY(client.StartFileDownload(1001, path));
        QByteArray requestBody; Put64(requestBody, 1001); Put64(requestBody, 0);
        const QByteArray request = Frame(ClientCommandType::FileDownloadRequest, requestBody);
        QCOMPARE(mock.Take(request.size()), request);
        mock.Reply(Frame(ClientCommandType::FileDownloadRequest, DownloadBody()) +
            DownloadChunkFrame() + Frame(ClientCommandType::FileDownloadComplete, TransferBody()));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.at(0).at(0).toBool());
        QVERIFY(target.open(QIODevice::ReadOnly));
        QCOMPARE(target.readAll(), QByteArray::fromHex("00ff01"));
        target.close();
    }

    void downloadToDefaultDirectoryPreservesNameAndExistingFiles()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString directory = temp.filePath(QStringLiteral("下载目录"));
        QVERIFY(QDir().mkpath(directory));
        QFile existing(QDir(directory).filePath(QStringLiteral("测试.bin")));
        QVERIFY(existing.open(QIODevice::WriteOnly));
        QCOMPARE(existing.write("keep"), qint64(4));
        existing.close();
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        const QStringList names = {QStringLiteral("测试 (1).bin"), QStringLiteral("测试 (2).bin"),
                                   QStringLiteral("测试 (3).bin")};
        for (const QString& name : names)
        {
            QVERIFY(client.StartFileDownloadToDirectory(1001, directory));
            QByteArray body; Put64(body, 1001); Put64(body, 0);
            const QByteArray request = Frame(ClientCommandType::FileDownloadRequest, body);
            QCOMPARE(mock.Take(request.size()), request);
            mock.Reply(Frame(ClientCommandType::FileDownloadRequest, DownloadBody()) +
                DownloadChunkFrame() + Frame(ClientCommandType::FileDownloadComplete, TransferBody()));
            QTRY_COMPARE(finished.size(), names.indexOf(name) + 1);
            QVERIFY(finished.last().at(0).toBool());
            QFile result(QDir(directory).filePath(name));
            QVERIFY(result.open(QIODevice::ReadOnly));
            QCOMPARE(result.readAll(), QByteArray::fromHex("00ff01"));
            QVERIFY(finished.last().at(4).toString().contains(name));
        }
        QVERIFY(existing.open(QIODevice::ReadOnly));
        QCOMPARE(existing.readAll(), QByteArray("keep"));
        existing.close();
        const auto entries = QDir(directory).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot);
        QCOMPARE(entries.size(), 4);
    }

    void downloadToDefaultDirectoryRejectsUnsafeName()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        QVERIFY(client.StartFileDownloadToDirectory(1001, temp.path()));
        QByteArray body; Put64(body, 1001); Put64(body, 0);
        QCOMPARE(mock.Take(Frame(ClientCommandType::FileDownloadRequest, body).size()),
                 Frame(ClientCommandType::FileDownloadRequest, body));
        mock.Reply(Frame(ClientCommandType::FileDownloadRequest, DownloadBody(true, 3, 0, QStringLiteral("../escape.bin"))));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QVERIFY(!client.IsConnected());
        QVERIFY(QDir(temp.path()).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
    }

    void cancelDefaultDownloadRemovesTemporaryFile()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        QVERIFY(client.StartFileDownloadToDirectory(1001, temp.path()));
        QByteArray body; Put64(body, 1001); Put64(body, 0);
        QCOMPARE(mock.Take(Frame(ClientCommandType::FileDownloadRequest, body).size()),
                 Frame(ClientCommandType::FileDownloadRequest, body));
        mock.Reply(Frame(ClientCommandType::FileDownloadRequest, DownloadBody()));
        QTRY_VERIFY(!QDir(temp.path()).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
        client.CancelFileTransfer();
        QByteArray cancel; Put64(cancel, 2001);
        QCOMPARE(mock.Take(Frame(ClientCommandType::FileUploadCancel, cancel).size()),
                 Frame(ClientCommandType::FileUploadCancel, cancel));
        mock.Reply(Frame(ClientCommandType::FileUploadCancel, TransferBody(true, 1001, 2001, 0)));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QVERIFY(QDir(temp.path()).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
    }

    void rejectedDownloadPreservesExistingFile()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        const QString path = temp.filePath(QStringLiteral("existing.bin"));
        QFile target(path);
        QVERIFY(target.open(QIODevice::WriteOnly));
        QCOMPARE(target.write("old"), qint64(3));
        target.close();
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        QVERIFY(client.StartFileDownload(1001, path));
        QByteArray body; Put64(body, 1001); Put64(body, 0);
        QCOMPARE(mock.Take(Frame(ClientCommandType::FileDownloadRequest, body).size()),
                 Frame(ClientCommandType::FileDownloadRequest, body));
        mock.Reply(Frame(ClientCommandType::FileDownloadRequest, DownloadBody(false, 0, 0, QString(), QStringLiteral("无权限"))));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QVERIFY(target.open(QIODevice::ReadOnly));
        QCOMPARE(target.readAll(), QByteArray("old"));
        target.close();
        QVERIFY(client.StartFileDownload(1001, path));
        QCOMPARE(mock.Take(Frame(ClientCommandType::FileDownloadRequest, body).size()),
                 Frame(ClientCommandType::FileDownloadRequest, body));
        mock.Reply(Frame(ClientCommandType::FileDownloadRequest, DownloadBody()) +
            DownloadChunkFrame() + Frame(ClientCommandType::FileDownloadComplete, TransferBody()));
        QTRY_COMPARE(finished.size(), 2);
        QVERIFY(finished.at(1).at(0).toBool());
        QVERIFY(target.open(QIODevice::ReadOnly));
        QCOMPARE(target.readAll(), QByteArray::fromHex("00ff01"));
        target.close();
    }

    void cancelUploadAfterCreate()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        QFile source(temp.filePath("upload.bin"));
        QVERIFY(source.open(QIODevice::WriteOnly));
        QCOMPARE(source.write("abc"), qint64(3));
        source.close();
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        QVERIFY(client.StartFileUpload(source.fileName(), 1));
        QByteArray create; Put32(create, 1); Put64(create, 3); PutText(create, "upload.bin");
        QCOMPARE(mock.Take(Frame(ClientCommandType::StreamUploadRequest, create).size()),
                 Frame(ClientCommandType::StreamUploadRequest, create));
        client.CancelFileTransfer();
        mock.Reply(Frame(ClientCommandType::StreamUploadRequest, StreamUploadBody(1234)));
        QByteArray cancel; Put64(cancel, 2001);
        QCOMPARE(mock.Take(Frame(ClientCommandType::FileUploadCancel, cancel).size()),
                 Frame(ClientCommandType::FileUploadCancel, cancel));
        mock.Reply(Frame(ClientCommandType::FileUploadCancel, TransferBody(true, 1001, 2001, 0)));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QVERIFY(!client.IsFileTransferActive());
    }

    void cancelUploadDuringDataTransfer()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        QFile source(temp.filePath("large.bin"));
        QVERIFY(source.open(QIODevice::WriteOnly));
        QVERIFY(source.resize(16 * 1024 * 1024));
        source.close();
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        QVERIFY(client.StartFileUpload(source.fileName(), 1));
        QByteArray create; Put32(create, 1); Put64(create, 16 * 1024 * 1024); PutText(create, "large.bin");
        QCOMPARE(mock.Take(Frame(ClientCommandType::StreamUploadRequest, create).size()),
                 Frame(ClientCommandType::StreamUploadRequest, create));
        QTcpServer dataServer;
        QVERIFY(dataServer.listen(QHostAddress::LocalHost, 0));
        mock.Reply(Frame(ClientCommandType::StreamUploadRequest, StreamUploadBody(dataServer.serverPort())));
        QTRY_VERIFY(dataServer.hasPendingConnections());
        QScopedPointer<QTcpSocket> dataPeer(dataServer.nextPendingConnection());
        client.CancelFileTransfer();
        QByteArray cancel; Put64(cancel, 2001);
        QCOMPARE(mock.Take(Frame(ClientCommandType::FileUploadCancel, cancel).size()),
                 Frame(ClientCommandType::FileUploadCancel, cancel));
        mock.Reply(Frame(ClientCommandType::FileUploadCancel, TransferBody(true, 1001, 2001, 0)));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QVERIFY(!client.IsFileTransferActive());
        QVERIFY(client.IsConnected());
    }

    void streamUploadResponseIsValidated()
    {
        QByteArray good = Frame(ClientCommandType::StreamUploadRequest, StreamUploadBody(9528));
        for (int split = 0; split < good.size(); ++split)
        {
            QByteArray buffer = good.left(split);
            ServerResponse response;
            QString error;
            QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Incomplete);
            buffer.append(good.mid(split));
            QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
            QCOMPARE(response.streamUpload.fileId, quint64(1001));
            QCOMPARE(response.streamUpload.transferId, quint64(2001));
            QCOMPARE(response.streamUpload.port, quint16(9528));
            QCOMPARE(response.streamUpload.token, QByteArray(16, 't'));
            QVERIFY(buffer.isEmpty());
        }
        QByteArray invalid = Frame(ClientCommandType::StreamUploadRequest, StreamUploadBody(0));
        ServerResponse response;
        QString error;
        QCOMPARE(TakeServerResponse(invalid, response, error), ResponseReadResult::Invalid);
    }

    void invalidDownloadChunkPreservesDestination()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        QVERIFY(mock.LoadProfile());
        QTemporaryDir temp;
        const QString path = temp.filePath("existing.bin");
        QFile target(path);
        QVERIFY(target.open(QIODevice::WriteOnly));
        QCOMPARE(target.write("old"), qint64(3));
        target.close();
        auto& client = ClientConnection::Instance();
        QSignalSpy finished(&client, &ClientConnection::FileTransferFinished);
        QVERIFY(client.StartFileDownload(1001, path));
        QByteArray request; Put64(request, 1001); Put64(request, 0);
        QCOMPARE(mock.Take(Frame(ClientCommandType::FileDownloadRequest, request).size()),
                 Frame(ClientCommandType::FileDownloadRequest, request));
        mock.Reply(Frame(ClientCommandType::FileDownloadRequest, DownloadBody()) +
                   DownloadChunkFrame(2001, 1));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QVERIFY(!client.IsConnected());
        QVERIFY(target.open(QIODevice::ReadOnly));
        QCOMPARE(target.readAll(), QByteArray("old"));
        target.close();
    }

    void fragmentedAndCoalescedResponses()
    {
        const QByteArray registration = QByteArray::fromHex("0000000100032001");
        const QByteArray login = QByteArray::fromHex("0000000100030800");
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
            QCOMPARE(response.type, ClientCommandType::CreateUserRequest);
            QVERIFY(response.succeeded);
            QCOMPARE(buffer, login);
            QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
            QCOMPARE(response.type, ClientCommandType::LoginRequest);
            QVERIFY(!response.succeeded);
            QVERIFY(buffer.isEmpty());
        }
    }

    void invalidResponse_data()
    {
        QTest::addColumn<QByteArray>("frame");
        QTest::newRow("old-version") << QByteArray::fromHex("0000000100012001");
        QTest::newRow("version-two") << QByteArray::fromHex("000000010002000401");
        QTest::newRow("old-response-type") << QByteArray::fromHex("0000000100038001");
        QTest::newRow("length") << QByteArray::fromHex("ffffffff000320");
        QTest::newRow("type") << QByteArray::fromHex("0000000100030901");
        QTest::newRow("unknown-category") << QByteArray::fromHex("000000010003f801");
        QTest::newRow("unknown-file-operation") << QByteArray::fromHex("00000000000318");
        QTest::newRow("removed-upload-create") << Frame(static_cast<ClientCommandType>(0x19), TransferBody());
        QTest::newRow("removed-upload-chunk") << Frame(static_cast<ClientCommandType>(0x1a), TransferBody());
        QTest::newRow("result") << QByteArray::fromHex("0000000100032002");
    }

    void invalidResponse()
    {
        QFETCH(QByteArray, frame);
        ServerResponse response;
        QString error;
        QCOMPARE(TakeServerResponse(frame, response, error), ResponseReadResult::Invalid);
        QVERIFY(!error.isEmpty());
    }

    void fileResponseFrameBoundaries()
    {
        QList<QByteArray> frames;
        for (ClientCommandType type : {ClientCommandType::FileUploadComplete,
                           ClientCommandType::FileUploadCancel, ClientCommandType::FileDownloadComplete})
            frames.append(Frame(type, TransferBody()));
        frames.append(Frame(ClientCommandType::FileUploadCancel, TransferBody(false, 0, 0, 0, QStringLiteral("任务不存在"))));
        frames.append(Frame(ClientCommandType::FileDownloadRequest, DownloadBody()));
        frames.append(Frame(ClientCommandType::FileDownloadRequest, DownloadBody(false, 0, 0, QString(), QStringLiteral("无权限"))));
        frames.append(DownloadChunkFrame());
        QByteArray coalesced;
        for (const QByteArray& frame : frames)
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
            coalesced.append(frame);
        }
        for (const QByteArray& frame : frames)
        {
            ServerResponse response;
            QString error;
            QCOMPARE(TakeServerResponse(coalesced, response, error), ResponseReadResult::Complete);
            QCOMPARE(response.type, static_cast<ClientCommandType>(static_cast<quint8>(frame.at(6))));
            if (response.type == ClientCommandType::FileDownloadRequest && response.succeeded)
            {
                QCOMPARE(response.fileDownload.fileName, QStringLiteral("测试.bin"));
                QCOMPARE(response.fileDownload.fileSize, quint64(3));
                QCOMPARE(response.fileDownload.nextOffset, quint64(0));
            }
            else if (response.type == ClientCommandType::FileDownloadChunk)
            {
                QCOMPARE(response.fileDownloadChunk.transferId, quint64(2001));
                QCOMPARE(response.fileDownloadChunk.offset, quint64(0));
                QCOMPARE(response.fileDownloadChunk.data, QByteArray::fromHex("00ff01"));
            }
            else if (response.type == ClientCommandType::FileUploadCancel && !response.succeeded)
                QCOMPARE(response.fileTransfer.errorMessage, QStringLiteral("任务不存在"));
            else if (response.type != ClientCommandType::FileDownloadRequest)
            {
                QCOMPARE(response.fileTransfer.fileId, quint64(1001));
                QCOMPARE(response.fileTransfer.transferId, quint64(2001));
                QCOMPARE(response.fileTransfer.nextOffset, quint64(3));
            }
        }
        QVERIFY(coalesced.isEmpty());
    }

    void malformedFileResponses_data()
    {
        QTest::addColumn<QByteArray>("frame");
        QByteArray body = TransferBody();
        body[0] = '\2';
        QTest::newRow("result-flag") << Frame(ClientCommandType::FileUploadComplete, body);
        QTest::newRow("result-short") << Frame(ClientCommandType::FileUploadComplete, TransferBody().left(26));
        QTest::newRow("result-zero-file") << Frame(ClientCommandType::FileUploadComplete, TransferBody(true, 0));
        QTest::newRow("result-zero-task") << Frame(ClientCommandType::FileUploadComplete, TransferBody(true, 1001, 0));
        QTest::newRow("result-trailing") << Frame(ClientCommandType::FileUploadCancel, TransferBody() + 'x');
        QTest::newRow("success-with-error") << Frame(ClientCommandType::FileDownloadComplete,
            TransferBody(true, 1001, 2001, 3, "error"));
        body = TransferBody(false, 0, 0, 0, "error");
        body[body.size() - 1] = char(0xff);
        QTest::newRow("error-utf8") << Frame(ClientCommandType::FileUploadComplete, body);
        body = TransferBody();
        body[25] = '\1';
        QTest::newRow("error-length") << Frame(ClientCommandType::FileUploadComplete, body);
        QTest::newRow("download-offset") << Frame(ClientCommandType::FileDownloadRequest, DownloadBody(true, 3, 4));
        QTest::newRow("download-empty-name") << Frame(ClientCommandType::FileDownloadRequest, DownloadBody(true, 3, 0, QString()));
        QTest::newRow("download-long-name") << Frame(ClientCommandType::FileDownloadRequest, DownloadBody(true, 3, 0, QString(256, 'x')));
        QTest::newRow("download-trailing") << Frame(ClientCommandType::FileDownloadRequest, DownloadBody() + 'x');
        body = DownloadBody();
        body[35] = char(0xff);
        QTest::newRow("download-name-utf8") << Frame(ClientCommandType::FileDownloadRequest, body);
        QTest::newRow("chunk-empty") << DownloadChunkFrame(2001, 0, QByteArray());
        QTest::newRow("chunk-too-large") << DownloadChunkFrame(2001, 0, QByteArray(65537, 'x'));
        QTest::newRow("chunk-zero-task") << DownloadChunkFrame(0);
        QTest::newRow("chunk-offset-overflow") << DownloadChunkFrame(2001, Q_UINT64_C(0xffffffffffffffff));
    }

    void malformedFileResponses()
    {
        QFETCH(QByteArray, frame);
        const QByteArray original = frame;
        ServerResponse response;
        response.type = ClientCommandType::LoginRequest;
        QString error;
        QCOMPARE(TakeServerResponse(frame, response, error), ResponseReadResult::Invalid);
        QVERIFY(!error.isEmpty());
        QCOMPARE(frame, original);
        QCOMPARE(response.type, ClientCommandType::LoginRequest);
    }

    void maximumFileChunkAndEmptyDownload()
    {
        QByteArray buffer = DownloadChunkFrame(2001, 123, QByteArray(65536, '\0'));
        ServerResponse response;
        QString error;
        QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
        QCOMPARE(response.fileDownloadChunk.offset, quint64(123));
        QCOMPARE(response.fileDownloadChunk.data.size(), 65536);
        buffer = Frame(ClientCommandType::FileDownloadRequest, DownloadBody(true, 0)) +
            Frame(ClientCommandType::FileDownloadComplete, TransferBody(true, 1001, 2001, 0));
        QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
        QVERIFY(response.succeeded);
        QCOMPARE(response.fileDownload.fileSize, quint64(0));
        QCOMPARE(TakeServerResponse(buffer, response, error), ResponseReadResult::Complete);
        QVERIFY(response.succeeded);
        QVERIFY(buffer.isEmpty());
    }

    void fileSignalsDoNotConsumePendingProfile()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        auto& client = ClientConnection::Instance();
        QSignalSpy results(&client, &ClientConnection::FileTransferResultReceived);
        QSignalSpy downloads(&client, &ClientConnection::FileDownloadResponseReceived);
        QSignalSpy chunks(&client, &ClientConnection::FileDownloadChunkReceived);
        SelfInformation::Instance().Refresh();
        QCOMPARE(mock.Take(MessageHeaderSize), QByteArray::fromHex("00000000000328"));
        mock.Reply(Frame(ClientCommandType::FileUploadComplete, TransferBody()) + Frame(ClientCommandType::FileDownloadRequest, DownloadBody()) +
            DownloadChunkFrame() + Frame(ClientCommandType::FileDownloadComplete, TransferBody()) + ProfileFrame());
        QTRY_VERIFY(SelfInformation::Instance().IsReady());
        QCOMPARE(results.size(), 2);
        QCOMPARE(downloads.size(), 1);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(qvariant_cast<FileTransferStatus>(results.at(1).at(1)).nextOffset, quint64(3));
        QCOMPARE(qvariant_cast<FileDownloadResponse>(downloads.at(0).at(0)).fileName, QStringLiteral("测试.bin"));
        QCOMPARE(qvariant_cast<FileDownloadChunk>(chunks.at(0).at(0)).data, QByteArray::fromHex("00ff01"));
        QVERIFY(client.IsConnected());
        QVERIFY(!client.IsBusy());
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
            "0000001f0003200005616c69636500087061737331323334000ce6b58be8af95e794a8e688b7");
        QTRY_COMPARE(received, expectedRegistration);
        SendCreateUserRequest();
        QTest::qWait(25);
        QCOMPARE(received, expectedRegistration);

        // Deliberately split the header and body across separate TCP writes.
        peer->write(QByteArray::fromHex("0000000100"));
        peer->flush();
        QTest::qWait(25);
        QVERIFY(ClientConnection::Instance().IsBusy());
        peer->write(QByteArray::fromHex("032001"));
        peer->flush();
        QTRY_VERIFY(!ClientConnection::Instance().IsBusy());
        QCOMPARE(tabs->currentIndex(), 0);
        QCOMPARE(loginAccount->text(), QStringLiteral("alice"));
        QVERIFY(registerPassword->text().isEmpty());

        received.clear();
        loginPassword->setText("wrong123");
        page.findChild<QPushButton*>("loginButton")->click();
        QTRY_COMPARE(received, QByteArray::fromHex(
            "000000110003080005616c696365000877726f6e67313233"));
        peer->write(QByteArray::fromHex("0000000100030800"));
        peer->flush();
        QTRY_VERIFY(!ClientConnection::Instance().IsBusy());
        QVERIFY(status->text().contains(QStringLiteral("登录失败")));
        QVERIFY(tabs->isVisible());

        received.clear();
        loginPassword->setText("pass1234");
        page.findChild<QPushButton*>("loginButton")->click();
        QTRY_COMPARE(received, QByteArray::fromHex(
            "000000110003080005616c69636500087061737331323334"));
        peer->write(QByteArray::fromHex("0000000100030801"));
        peer->flush();
        QTRY_VERIFY(chat.isVisible());
        QVERIFY(!page.isVisible());
        QTRY_VERIFY(received.endsWith(QByteArray::fromHex("00000000000328")));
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
            "0000001700032801000000010005616c6963650009e788b1e4b8bde4b89d"));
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
        QTest::newRow("profile-failure-trailing") << Frame(ClientCommandType::SelfInformationRequest, QByteArray::fromHex("0001"));
        QTest::newRow("profile-invalid-result") << Frame(ClientCommandType::SelfInformationRequest, QByteArray(1, '\2'));
        QTest::newRow("profile-room-zero") << ProfileFrame("alice", "Alice", 0);
        QTest::newRow("profile-invalid-account") << ProfileFrame("bad account", "Alice");
        QTest::newRow("profile-nickname-length") << ProfileFrame("alice", QString(129, 'x'));
        QByteArray frame = ProfileFrame();
        frame[frame.size() - 1] = char(0xff);
        QTest::newRow("profile-invalid-utf8") << frame;
        frame = ProfileFrame();
        frame[MessageHeaderSize + 5] = char(0x7f);
        QTest::newRow("profile-field-overflow") << frame;
        QTest::newRow("chat-empty") << ChatFrame(QString());
        QTest::newRow("chat-room-zero") << ChatFrame("hello", 0);
        frame = ChatFrame("hello");
        frame[frame.size() - 1] = char(0xff);
        QTest::newRow("chat-invalid-utf8") << frame;
        QByteArray body = ChatFrame("hello").mid(MessageHeaderSize);
        body.append('x');
        QTest::newRow("chat-trailing-data") << Frame(ClientCommandType::GroupChatRequest, body);
        QTest::newRow("chat-old-without-nickname") << Frame(ClientCommandType::GroupChatRequest,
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

    void messageTextCanBeSelectedAndCopied()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        ChatRoomMainWindow chat;
        chat.BeginSession();
        chat.show();
        QVERIFY(mock.LoadProfile());
        chat.activateWindow();
        QTRY_VERIFY(chat.isActiveWindow());
        const QString id = QStringLiteral("16394076775215603478");
        const QString message = QStringLiteral("文件：Qt5Core.dll\n文件 ID：%1").arg(id);
        mock.Reply(ChatFrame(message));
        auto* list = chat.findChild<QListWidget*>("messageList");
        QTRY_COMPARE(list->count(), 1);
        auto* editor = list->itemWidget(list->item(0))->findChild<QTextEdit*>("messageBody");
        QVERIFY(editor);
        QVERIFY(editor->isReadOnly());
        QTextCursor cursor(editor->document());
        const int start = editor->toPlainText().indexOf(id);
        QVERIFY(start >= 0);
        cursor.setPosition(start);
        const QPoint startPoint = editor->cursorRect(cursor).center();
        cursor.setPosition(start + id.size());
        const QPoint endPoint = editor->cursorRect(cursor).center();
        QTest::mousePress(editor->viewport(), Qt::LeftButton, Qt::NoModifier, startPoint);
        QMouseEvent move(QEvent::MouseMove, endPoint, editor->viewport()->mapToGlobal(endPoint),
            Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(editor->viewport(), &move);
        QTest::mouseRelease(editor->viewport(), Qt::LeftButton, Qt::NoModifier, endPoint);
        QCOMPARE(editor->textCursor().selectedText(), id);
        QTRY_VERIFY(editor->hasFocus());
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QApplication::clipboard()->text(), id);
        QCOMPARE(editor->toPlainText(), message);
    }

    void downloadIdDialogHasReadableWidth()
    {
        MockServer mock;
        QVERIFY(mock.Login());
        ChatRoomMainWindow chat;
        chat.BeginSession();
        chat.show();
        QVERIFY(mock.LoadProfile());
        auto* button = chat.findChild<QPushButton*>("downloadButton");
        QVERIFY(button && button->isEnabled());
        bool checked = false;
        bool fits = false;
        QTimer::singleShot(0, &chat, [&]()
        {
            auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget());
            if (!dialog) return;
            auto* input = dialog->findChild<QLineEdit*>();
            if (input)
            {
                const QString id = QStringLiteral("18446744073709551615");
                input->setText(id);
                checked = dialog->width() >= 420 && dialog->labelText() == QStringLiteral("文件 ID：");
                fits = input->contentsRect().width() >= input->fontMetrics().width(id) + 16;
            }
            dialog->reject();
        });
        QTest::mouseClick(button, Qt::LeftButton);
        QVERIFY(checked);
        QVERIFY(fits);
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
        QCOMPARE(mock.Take(MessageHeaderSize), QByteArray::fromHex("00000000000328"));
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
        const QByteArray expected = Frame(ClientCommandType::GroupChatRequest, body);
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
        QCOMPARE(mock.Take(MessageHeaderSize), QByteArray::fromHex("00000000000328"));
        mock.Reply(Frame(ClientCommandType::SelfInformationRequest, QByteArray(1, '\0')));
        QTRY_VERIFY(!SelfInformation::Instance().IsLoading());
        QVERIFY(!SelfInformation::Instance().IsReady());
        QVERIFY(retry->isVisible());
        QVERIFY(retry->isEnabled());
        editor->setPlainText(QStringLiteral("保留草稿"));
        QVERIFY(!send->isEnabled());
        QTest::keyClick(editor, Qt::Key_Return);
        QCOMPARE(editor->toPlainText(), QStringLiteral("保留草稿"));
        retry->click();
        QCOMPARE(mock.Take(MessageHeaderSize), QByteArray::fromHex("00000000000328"));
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
            expected.append(Frame(ClientCommandType::GroupChatRequest, body));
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
        QCOMPARE(mock.Take(MessageHeaderSize), QByteArray::fromHex("00000000000328"));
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
        QCOMPARE(mock.Take(MessageHeaderSize), QByteArray::fromHex("00000000000328"));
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
            "00000012000308000474657374000ae5af86e7a08131323334"));
        peer->write(QByteArray::fromHex("0000000100032001"));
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
        peer->write(QByteArray::fromHex("0000000100030800"));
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

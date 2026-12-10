#pragma once

#include "HandleServerMessage.h"
#include <QtCore/QVector>
#include <QtWidgets/QMainWindow>
#include <memory>

namespace Ui { class ChatRoomMainWindow; }
class ClientConnection;
class SelfInformation;

class ChatRoomMainWindow final : public QMainWindow
{
    Q_OBJECT

public:
    explicit ChatRoomMainWindow(QWidget* parent = nullptr);
    ~ChatRoomMainWindow() override;
    void BeginSession();
    void ClearSession();

signals:
    void ReturnToLoginRequested();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void RefreshState();
    void SendMessage();
    void UploadFile();
    void DownloadFile();
    void ReceiveMessage(const GroupChatMessage& message);
    void AppendMessage(const GroupChatMessage& message, bool outgoing);
    void RelayoutMessages();
    void ShowNotice(const QString& message, bool isError);

    std::unique_ptr<Ui::ChatRoomMainWindow> ui_;
    ClientConnection& connection_;
    SelfInformation& information_;
    QVector<GroupChatMessage> deferredMessages_;
    bool active_ = false;
    bool composing_ = false;
    bool relayoutScheduled_ = false;
};

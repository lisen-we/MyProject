#include "ChatRoomMainWindow.h"

#include "SendClientMessage.h"
#include "SelfInformation.h"
#include "ui_ChatRoomMainWindow.h"
#include <QtCore/QTimer>
#include <QtCore/QtMath>
#include <QtCore/QStandardPaths>
#include <QtCore/QDir>
#include <QtGui/QInputMethodEvent>
#include <QtGui/QKeyEvent>
#include <QtGui/QTextDocument>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QLabel>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QTextEdit>
#include <QtWidgets/QVBoxLayout>

namespace
{
    // Message rows are runtime content; the surrounding layout lives in the .ui file.
    class MessageBubble final : public QWidget
    {
    public:
        MessageBubble(const GroupChatMessage& message, bool outgoing, QWidget* parent)
            : QWidget(parent)
        {
            setObjectName(QStringLiteral("messageBubble"));
            setProperty("outgoing", outgoing);
            auto* row = new QHBoxLayout(this);
            row->setContentsMargins(10, 6, 10, 6);
            row->setSpacing(10);
            auto* avatar = new QLabel;
            avatar->setObjectName(QStringLiteral("messageAvatar"));
            avatar->setFixedSize(40, 40);
            avatar->setPixmap(QPixmap(SelfInformation::AvatarResource()).scaled(
                40, 40, Qt::KeepAspectRatio, Qt::SmoothTransformation));
            auto* content = new QVBoxLayout;
            content->setContentsMargins(0, 0, 0, 0);
            content->setSpacing(5);
            nickname_ = new QLabel(message.senderNickname);
            nickname_->setObjectName(QStringLiteral("senderNickname"));
            nickname_->setTextFormat(Qt::PlainText);
            nickname_->setWordWrap(true);
            nickname_->setStyleSheet(QStringLiteral("color: #7c8692; font-size: 12px;"));
            nickname_->setAlignment(outgoing ? Qt::AlignRight : Qt::AlignLeft);
            body_ = new QTextEdit;
            body_->setObjectName(QStringLiteral("messageBody"));
            body_->setReadOnly(true);
            body_->setAcceptRichText(false);
            body_->setPlainText(message.text);
            body_->setFrameShape(QFrame::NoFrame);
            body_->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
            body_->setFocusPolicy(Qt::ClickFocus);
            body_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            body_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            body_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
            body_->document()->setDocumentMargin(0);
            body_->setStyleSheet(QStringLiteral(
                "QTextEdit { background: %1; color: #18212a; border: none; "
                "border-radius: 8px; padding: 10px 12px; }")
                .arg(outgoing ? QStringLiteral("#95ec69") : QStringLiteral("#e9edf1")));
            content->addWidget(nickname_, 0, outgoing ? Qt::AlignRight : Qt::AlignLeft);
            content->addWidget(body_, 0, outgoing ? Qt::AlignRight : Qt::AlignLeft);
            if (outgoing) row->addStretch(1);
            if (!outgoing) row->addWidget(avatar, 0, Qt::AlignTop);
            row->addLayout(content);
            if (outgoing) row->addWidget(avatar, 0, Qt::AlignTop);
            if (!outgoing) row->addStretch(1);
        }

        QSize SizeForWidth(int width)
        {
            body_->ensurePolished();
            const int maximum = qMax(80, qMin(560, width * 7 / 10 - 40));
            QTextDocument measure;
            measure.setDefaultFont(body_->font());
            measure.setDocumentMargin(0);
            QTextOption option;
            option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
            measure.setDefaultTextOption(option);
            measure.setPlainText(body_->toPlainText());
            measure.setTextWidth(-1);
            const int bubbleWidth = qBound(54, qCeil(measure.idealWidth()) + 26, maximum);
            measure.setTextWidth(bubbleWidth - 24);
            const int bodyHeight = qCeil(measure.size().height()) + 24;
            body_->setFixedSize(bubbleWidth, bodyHeight);
            nickname_->ensurePolished();
            const QFontMetrics metrics(nickname_->font());
            const int nicknameWidth = qBound(bubbleWidth, metrics.width(nickname_->text()), maximum);
            const int nicknameHeight = metrics.boundingRect(QRect(0, 0, nicknameWidth, 10000),
                Qt::TextWordWrap, nickname_->text()).height();
            nickname_->setFixedSize(nicknameWidth, qMax(metrics.height(), nicknameHeight));
            layout()->invalidate();
            // Explicit sizing avoids stale nested-layout hints during viewport resize.
            return QSize(width, qMax(40, bodyHeight + nickname_->height() + 5) + 12);
        }

    private:
        QLabel* nickname_;
        QTextEdit* body_;
    };
}

ChatRoomMainWindow::ChatRoomMainWindow(QWidget* parent)
    : QMainWindow(parent), ui_(new Ui::ChatRoomMainWindow),
      connection_(ClientConnection::Instance()), information_(SelfInformation::Instance())
{
    ui_->setupUi(this);
    const QPixmap avatar(SelfInformation::AvatarResource());
    ui_->selfAvatar->setPixmap(avatar.scaled(48, 48, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    ui_->roomAvatar->setPixmap(avatar.scaled(40, 40, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    ui_->messageList->setSelectionMode(QAbstractItemView::NoSelection);
    ui_->messageList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ui_->messageList->viewport()->installEventFilter(this);
    ui_->messageEdit->installEventFilter(this);
    connect(ui_->sendButton, &QPushButton::clicked, this, &ChatRoomMainWindow::SendMessage);
    connect(ui_->uploadButton, &QPushButton::clicked, this, &ChatRoomMainWindow::UploadFile);
    connect(ui_->downloadButton, &QPushButton::clicked, this, &ChatRoomMainWindow::DownloadFile);
    connect(ui_->cancelTransferButton, &QPushButton::clicked, &connection_, &ClientConnection::CancelFileTransfer);
    connect(&connection_, &ClientConnection::FileTransferProgress, this, [this](quint64 done, quint64 total)
    {
        if (active_) ShowNotice(QStringLiteral("文件传输：%1 / %2 字节").arg(done).arg(total), false);
    });
    connect(&connection_, &ClientConnection::FileTransferFinished, this,
        [this](bool succeeded, bool upload, quint64 fileId, const QString& name, const QString& message)
    {
        if (!active_) return;
        ShowNotice(message, !succeeded);
        if (succeeded && upload)
        {
            const auto profile = information_.Profile();
            GroupChatMessage notification;
            notification.roomId = profile.roomId;
            notification.senderAccount = profile.account;
            notification.senderNickname = profile.nickname;
            notification.text = QStringLiteral("文件：%1\n文件 ID：%2").arg(name).arg(fileId);
            if (SendGroupChatRequest(profile.roomId, notification.text))
                AppendMessage(notification, true);
            else
                ShowNotice(QStringLiteral("上传完成，文件 ID：%1。请手动分享给聊天室成员。").arg(fileId), true);
        }
    });
    connect(ui_->messageEdit, &QPlainTextEdit::textChanged, this, &ChatRoomMainWindow::RefreshState);
    connect(ui_->logoutButton, &QPushButton::clicked, this, &ChatRoomMainWindow::ReturnToLoginRequested);
    connect(ui_->retryProfileButton, &QPushButton::clicked, &information_, &SelfInformation::Refresh);
    connect(&connection_, &ClientConnection::GroupChatReceived, this, &ChatRoomMainWindow::ReceiveMessage);
    connect(&connection_, &ClientConnection::StateChanged, this, [this]()
    {
        if (!active_) return;
        RefreshState();
        if (!connection_.IsConnected())
            ShowNotice(QStringLiteral("连接已断开，当前记录已保留。请返回登录后重新连接。"), true);
    });
    connect(&connection_, &ClientConnection::StatusMessage, this,
        [this](const QString& message, bool error) { if (active_) ShowNotice(message, error); });
    connect(&information_, &SelfInformation::Changed, this, [this]()
    {
        if (!active_) return;
        RefreshState();
        if (information_.IsReady())
        {
            const auto waiting = deferredMessages_;
            deferredMessages_.clear();
            for (const auto& message : waiting) ReceiveMessage(message);
        }
        else if (!information_.Error().isEmpty())
            ShowNotice(information_.Error(), true);
    });
    RefreshState();
}

ChatRoomMainWindow::~ChatRoomMainWindow() = default;

void ChatRoomMainWindow::BeginSession()
{
    ClearSession();
    information_.Clear();
    active_ = true;
    RefreshState();
    ShowNotice(QStringLiteral("正在获取个人资料，请稍候…"), false);
}

void ChatRoomMainWindow::ClearSession()
{
    active_ = false;
    composing_ = false;
    deferredMessages_.clear();
    ui_->messageList->clear();
    ui_->messageEdit->clear();
    ui_->roomPreview->setText(QStringLiteral("与聊天室成员开始交流"));
    ui_->roomTitle->setText(QStringLiteral("聊天室 ID：正在获取…"));
    ui_->roomEntryTitle->setText(QStringLiteral("当前聊天室"));
    ui_->selfNickname->setText(QStringLiteral("正在获取昵称…"));
    ui_->selfAccount->clear();
    RefreshState();
}

void ChatRoomMainWindow::RefreshState()
{
    const bool online = connection_.IsConnected() && connection_.IsAuthenticated();
    const bool ready = active_ && online && information_.IsReady() && !connection_.IsBusy();
    ui_->sendButton->setEnabled(ready && !ui_->messageEdit->toPlainText().trimmed().isEmpty());
    ui_->uploadButton->setEnabled(ready && !connection_.IsFileTransferActive());
    ui_->downloadButton->setEnabled(ready && !connection_.IsFileTransferActive());
    ui_->cancelTransferButton->setEnabled(online && connection_.IsFileTransferActive());
    ui_->messageEdit->setEnabled(active_);
    ui_->connectionStatus->setText(online ? QStringLiteral("● 已连接") : QStringLiteral("● 已断开"));
    ui_->connectionStatus->setStyleSheet(online
        ? QStringLiteral("color: #15946b;") : QStringLiteral("color: #c24142;"));
    ui_->logoutButton->setText(online ? QStringLiteral("退出登录") : QStringLiteral("返回登录"));
    ui_->retryProfileButton->setVisible(active_ && online && !information_.IsReady());
    ui_->retryProfileButton->setEnabled(!information_.IsLoading() && !connection_.IsBusy());
    const auto& profile = information_.Profile();
    if (!profile.nickname.isEmpty()) ui_->selfNickname->setText(profile.nickname);
    const QString account = profile.account.isEmpty() ? connection_.AuthenticatedAccount() : profile.account;
    ui_->selfAccount->setText(account.isEmpty() ? QString() : QStringLiteral("账号：%1").arg(account));
    if (profile.roomId != 0)
    {
        ui_->roomTitle->setText(QStringLiteral("聊天室 ID：%1").arg(profile.roomId));
        ui_->roomEntryTitle->setText(QStringLiteral("聊天室 %1").arg(profile.roomId));
    }
}

void ChatRoomMainWindow::UploadFile()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("选择要上传的文件"));
    if (!path.isEmpty() && !connection_.StartFileUpload(path, information_.Profile().roomId))
        ShowNotice(QStringLiteral("无法开始上传，请检查文件和连接状态。"), true);
}

void ChatRoomMainWindow::DownloadFile()
{
    QInputDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("下载文件"));
    dialog.setLabelText(QStringLiteral("文件 ID："));
    dialog.setInputMode(QInputDialog::TextInput);
    dialog.setMinimumWidth(420);
    dialog.resize(420, dialog.sizeHint().height());
    if (dialog.exec() != QDialog::Accepted) return;
    const QString text = dialog.textValue().trimmed();
    bool valid = false;
    const quint64 fileId = text.toULongLong(&valid);
    if (!valid || fileId == 0)
    {
        ShowNotice(QStringLiteral("请输入有效的文件 ID。"), true);
        return;
    }
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (directory.isEmpty() || !connection_.StartFileDownloadToDirectory(fileId, directory))
        ShowNotice(QStringLiteral("无法开始下载，请检查系统下载目录和连接状态。"), true);
    else
        ShowNotice(QStringLiteral("正在下载到：%1").arg(QDir::toNativeSeparators(directory)), false);
}

void ChatRoomMainWindow::SendMessage()
{
    if (!active_) return;
    const QString text = ui_->messageEdit->toPlainText();
    const auto profile = information_.Profile();
    if (!SendGroupChatRequest(profile.roomId, text)) return;
    GroupChatMessage message;
    message.roomId = profile.roomId;
    message.senderAccount = profile.account;
    message.senderNickname = profile.nickname;
    message.text = text;
    AppendMessage(message, true);
    ui_->messageEdit->clear();
    ui_->messageEdit->setFocus();
    ShowNotice(QStringLiteral("消息已加入发送队列。"), false);
}

void ChatRoomMainWindow::ReceiveMessage(const GroupChatMessage& message)
{
    if (!active_) return;
    if (!information_.IsReady())
    {
        deferredMessages_.append(message);
        return;
    }
    if (message.roomId != information_.Profile().roomId) return;
    AppendMessage(message, message.senderAccount == information_.Profile().account);
}

void ChatRoomMainWindow::AppendMessage(const GroupChatMessage& message, bool outgoing)
{
    auto* scroll = ui_->messageList->verticalScrollBar();
    const bool follow = scroll->value() >= scroll->maximum() - 24;
    auto* item = new QListWidgetItem;
    auto* bubble = new MessageBubble(message, outgoing, ui_->messageList);
    item->setSizeHint(bubble->SizeForWidth(ui_->messageList->viewport()->width()));
    ui_->messageList->addItem(item);
    ui_->messageList->setItemWidget(item, bubble);
    ui_->roomPreview->setText(QStringLiteral("%1：%2").arg(message.senderNickname, message.text.simplified()));
    if (follow)
        QTimer::singleShot(0, this, [this]() { ui_->messageList->scrollToBottom(); });
}

void ChatRoomMainWindow::RelayoutMessages()
{
    const int width = ui_->messageList->viewport()->width();
    for (int index = 0; index < ui_->messageList->count(); ++index)
    {
        auto* item = ui_->messageList->item(index);
        auto* bubble = static_cast<MessageBubble*>(ui_->messageList->itemWidget(item));
        if (bubble) item->setSizeHint(bubble->SizeForWidth(width));
    }
}

bool ChatRoomMainWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == ui_->messageEdit)
    {
        if (event->type() == QEvent::InputMethod)
            composing_ = !static_cast<QInputMethodEvent*>(event)->preeditString().isEmpty();
        else if (event->type() == QEvent::KeyPress)
        {
            auto* key = static_cast<QKeyEvent*>(event);
            if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) &&
                !(key->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier)) && !composing_)
            {
                SendMessage();
                return true;
            }
        }
    }
    if (watched == ui_->messageList->viewport() && event->type() == QEvent::Resize && !relayoutScheduled_)
    {
        relayoutScheduled_ = true;
        QTimer::singleShot(0, this, [this]()
        {
            relayoutScheduled_ = false;
            RelayoutMessages();
        });
    }
    return QMainWindow::eventFilter(watched, event);
}

void ChatRoomMainWindow::ShowNotice(const QString& message, bool isError)
{
    ui_->noticeLabel->setText(message);
    ui_->noticeLabel->setStyleSheet(isError
        ? QStringLiteral("color: #bb3e42;") : QStringLiteral("color: #77818d;"));
}

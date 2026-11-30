#include "LoginPage.h"
#include "ChatRoomMainWindow.h"
#include "SendClientMessage.h"
#include "SelfInformation.h"
#include <QtWidgets/QApplication>

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("LinuxChatRoomQtClient"));
    LoginPage window;
    ChatRoomMainWindow chatRoom;
    //建立和服务器的连接
    auto& connection = ClientConnection::Instance();
    //保存的个人信息对象
    auto& information = SelfInformation::Instance();
    //登陆成功自动显示聊天室界面
    QObject::connect(&window, &LoginPage::LoginSucceeded, &chatRoom, [&]()
    {
        chatRoom.BeginSession();
        chatRoom.show();
        window.hide();
        information.Refresh();
    });
    QObject::connect(&chatRoom, &ChatRoomMainWindow::ReturnToLoginRequested, &window, [&]()
    {
        connection.DisconnectFromServer();
        information.Clear();
        chatRoom.ClearSession();
        window.show();
        chatRoom.hide();
    });
    QObject::connect(&app, &QCoreApplication::aboutToQuit,
        &connection, &ClientConnection::DisconnectFromServer);
    window.show();

    return app.exec();
}

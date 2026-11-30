#include "LoginPage.h"
#include "ChatRoomMainWindow.h"
#include "ClientMessage.h"
#include "SelfInformation.h"
#include <QtWidgets/QApplication>

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("LinuxChatRoomQtClient"));
    LoginPage window;
    ChatRoomMainWindow chatRoom;
    auto& connection = ClientConnection::Instance();
    auto& information = SelfInformation::Instance();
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

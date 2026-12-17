#include "RemoteCtrl_GUI.h"
#include <QtWidgets/QApplication>

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    RemoteCtrl_GUI window;
    window.show();
    return app.exec();
}

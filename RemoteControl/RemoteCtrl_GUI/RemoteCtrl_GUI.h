#pragma once

#include <QtWidgets/QMainWindow>
#include "ui_RemoteCtrl_GUI.h"

class RemoteCtrl_GUI : public QMainWindow
{
    Q_OBJECT

public:
    RemoteCtrl_GUI(QWidget *parent = nullptr);
    ~RemoteCtrl_GUI();

private:
    Ui::RemoteCtrl_GUIClass ui;
};


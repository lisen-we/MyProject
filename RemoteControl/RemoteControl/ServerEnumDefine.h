#pragma once
#include <string>
enum class PacketCommand : WORD
{
    None = 0,
    ListDrives = 1, //枚举磁盘
    ListDirectory = 2,  //枚举文件夹
    OpenFile = 3, //打开文件
    DownLoadFile = 4, //下载文件
    MouseEvent = 5, //鼠标操作
    ScreenCapture = 6,
};
constexpr WORD CommandValue(PacketCommand command) noexcept
{
    //使用static_cast显示地将包命令转换成WORD类型
    return static_cast<WORD>(command);
}
enum class MouseAction : WORD
{
    Click = 0,
    DoubleClick = 1,
    Down = 2,
    Up = 3,
    Move = 4
};

enum class MouseButton : WORD
{
    Left = 0,
    Right = 1,
    Middle = 2,
    None = 4
};

typedef struct MouseEvent{
    MouseEvent()
    {
        mouseAction = MouseAction::Move;
        mouseButton = MouseButton::None;
        ptXY.x = 0;
        ptXY.y = 0;
    }
    MouseAction mouseAction;//点击，移动，双击
    MouseButton mouseButton;//左键，右键，中键
    POINT ptXY; //坐标
}MOUSE,*PMOUSE;
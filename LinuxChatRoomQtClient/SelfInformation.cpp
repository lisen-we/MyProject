#include "SelfInformation.h"

#include "SendClientMessage.h"
#include <QtCore/QCoreApplication>

SelfInformation& SelfInformation::Instance()
{
    static SelfInformation* information = new SelfInformation(QCoreApplication::instance());
    return *information;
}

SelfInformation::SelfInformation(QObject* parent) : QObject(parent)
{
    auto& connection = ClientConnection::Instance();
    connect(&connection, &ClientConnection::SelfInformationReceived,
        this, [this](const UserProfile& profile)
    {
        profile_ = profile;
        ready_ = true;
        loading_ = false;
        error_.clear();
        emit Changed();
    });
    connect(&connection, &ClientConnection::RequestFinished,
        this, [this](ClientCommandType type, bool succeeded)
    {
        if (type == ClientCommandType::SelfInformationRequest && !succeeded)
        {
            loading_ = false;
            ready_ = false;
            error_ = QStringLiteral("个人资料查询失败，请重试。");
            emit Changed();
        }
    });
    connect(&connection, &ClientConnection::StateChanged, this, [this]()
    {
        if (!ClientConnection::Instance().IsAuthenticated() && (ready_ || loading_))
        {
            ready_ = false;
            loading_ = false;
            emit Changed();
        }
    });
}

const UserProfile& SelfInformation::Profile() const { return profile_; }
bool SelfInformation::IsReady() const { return ready_; }
bool SelfInformation::IsLoading() const { return loading_; }
QString SelfInformation::Error() const { return error_; }

QString SelfInformation::AvatarResource()
{
    return QStringLiteral(":/chatroom/default_avatar.png");
}

void SelfInformation::Refresh()
{
    auto& connection = ClientConnection::Instance();
    if (!connection.IsConnected() || !connection.IsAuthenticated() || connection.IsBusy())
        return;
    loading_ = true;
    ready_ = false;
    error_.clear();
    emit Changed();
    SendGetInfRequest();
}

void SelfInformation::Clear()
{
    profile_ = UserProfile();
    error_.clear();
    loading_ = false;
    ready_ = false;
    emit Changed();
}

#pragma once

#include <QtCore/QObject>
#include <QtCore/QString>

struct UserProfile
{
    QString account;
    QString nickname;
    quint32 roomId = 0;
};
Q_DECLARE_METATYPE(UserProfile)

class SelfInformation final : public QObject
{
    Q_OBJECT

public:
    static SelfInformation& Instance();
    const UserProfile& Profile() const;
    bool IsReady() const;
    bool IsLoading() const;
    QString Error() const;
    static QString AvatarResource();
    void Refresh();
    void Clear();

signals:
    void Changed();

private:
    explicit SelfInformation(QObject* parent);
    UserProfile profile_;
    QString error_;
    bool ready_ = false;
    bool loading_ = false;
};

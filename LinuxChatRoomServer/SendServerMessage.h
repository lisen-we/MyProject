#pragma once
bool SendCreateUserResponse(int clientFd, int epollFd, bool registered);
bool SendUserLoginResponse(int clientFd, int epollFd, bool loggedIn);
struct UserProfile;
bool SendSelfInformationResponse(int clientFd, int epollFd, bool succeeded, const UserProfile& profile);
#include <cstdint>
#include <string>
bool FlushClientSendBuffer(int clientFd, int epollFd);
bool SendGroupChatMessage(int clientFd, int epollFd, std::uint32_t roomId,
    const std::string& account, const std::string& nickname, const std::string& text);

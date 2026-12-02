#pragma once
#include <cstdint>
#include <string>
struct UserProfile;

bool SendCreateUserResponse(int clientFd, int epollFd, bool registered);
bool SendUserLoginResponse(int clientFd, int epollFd, bool loggedIn);

bool SendSelfInformationResponse(int clientFd, int epollFd, bool succeeded, const UserProfile& profile);
bool FlushClientSendBuffer(int clientFd, int epollFd);
bool SendGroupChatMessage(int clientFd, int epollFd, std::uint32_t roomId,
    const std::string& account, const std::string& nickname, const std::string& text);
#include <cstdio>
#include <sys/socket.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <sys/epoll.h>
#include <cerrno>
#include <cstdint>
#include <unistd.h>
#include <cstring>
#include <string>
#include <array>
#include <unordered_map>
#include <stdexcept>
#include <iostream>
#include "HandleClientMessage.h"
#include "SendServerMessage.h"
namespace
{
    constexpr int maxClientCount = 100;
    constexpr std::uint16_t defaultPort = 9527;
    // 注册响应使用 7 字节消息头，正文 1 字节：1 成功，0 失败。

    int run_server(std::uint16_t port)
    {
        int server_socket, client_socket;
        sockaddr_in server_addr{}, client_addr{};
        socklen_t client_addr_len;
        int permissionEnable = 1;

        server_socket = socket(PF_INET, SOCK_STREAM, 0);
        if (server_socket == -1)
        {
            std::perror("socket");
            return 1;
        }
        setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &permissionEnable, sizeof(permissionEnable));
        server_addr.sin_family = AF_INET;
        server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        server_addr.sin_port = htons(port);
        if (bind(server_socket, (sockaddr*)&server_addr, sizeof(server_addr)) == -1)
        {
            std::perror("bind");
            close(server_socket);
            return 1;
        }
        if (listen(server_socket, maxClientCount) == -1)
        {
            std::perror("listen");
            close(server_socket);
            return 1;
        }
        std::cout << "Server listening on port " << port << std::endl;
        //epoll逻辑
        epoll_event listen_event{};
        const int epfd = epoll_create1(EPOLL_CLOEXEC);

        listen_event.data.fd = server_socket;
        listen_event.events = EPOLLIN; //默认使用水平触发
        //把 server_socket 加入 epfd 的监听集合，监听规则由 listen_event.events 指定
        epoll_ctl(epfd, EPOLL_CTL_ADD, server_socket, &listen_event);
        //events 用于接收本次哪些对象就绪了
        std::array<epoll_event, 100> events{};
        while (true)
        {
            const int count = epoll_wait(epfd, events.data(), static_cast<int>(events.size()), -1);
            if (count == -1)
            {
                if (errno == EINTR)
                    continue;
                break;
            }
            else if (count > 0)
            {
                for (int i = 0; i < count; i++)
                {
                    const int ready_fd = events[i].data.fd;   //接收到的发生事件的文件描述符
                    const int ready_fd_event = events[i].events;  //接收到的实际事件
                    if (ready_fd == server_socket)
                    {
                        client_addr_len = sizeof(client_addr);
                        client_socket = accept(server_socket, (sockaddr*)&client_addr, &client_addr_len);
                        epoll_event client_event{};
                        client_event.data.fd = client_socket;
                        client_event.events = EPOLLIN;
                        epoll_ctl(epfd, EPOLL_CTL_ADD, client_socket, &client_event);
                        sessions.emplace(client_socket, clientSession{});
                    }
                    else
                    {
                        // 广播失败可能已在本轮事件处理中关闭该连接。
                        if (sessions.find(ready_fd) == sessions.end())
                            continue;
                        if ((ready_fd_event & (EPOLLERR | EPOLLHUP)) != 0  //是否包含连接错误或者连接挂断
                            ||((ready_fd_event & EPOLLOUT) != 0
                                && !FlushClientSendBuffer(ready_fd, epfd)))
                        {
                            //包含EPOLLOUT事件但是更新失败的情况下也需要关闭客户端套接字
                            epoll_ctl(epfd, EPOLL_CTL_DEL, ready_fd, nullptr);
                            close(ready_fd);
                            sessions.erase(ready_fd);
                            continue;
                        }
                        if ((ready_fd_event & EPOLLIN) == 0)
                            continue;
                        char message[1024] = {};
                        const ssize_t receive_count = read(ready_fd, message, sizeof(message));
                        if (receive_count <= 0)
                        {
                            //读取失败需要将client从epfd实例中删掉
                            epoll_ctl(epfd, EPOLL_CTL_DEL, ready_fd, nullptr);
                            close(ready_fd); 
                            sessions.erase(ready_fd);
                            continue;
                        }
                        bool result = AppendClientMessage(ready_fd,message, receive_count);
                        if (result)
                        {
                            //数据接收完全从缓冲区中取出一帧进行解析
                            try {
                                while (ProcessClientMessage(ready_fd))
                                {
                                    const auto& parsed = sessions.at(ready_fd).parsedMessage;
                                    switch (parsed.header.type)
                                    {
                                    
                                    case ClientCommandType::CreateUserRequest:
                                    {
                                        const bool registered = HandleCreateUserRequest(parsed);
                                        std::cout << "Client fd = " << ready_fd
                                                  << (registered ? " registration succeeded" : " registration failed")
                                                  << std::endl;
                                        // 连接出错或发送队列超限时关闭连接。
                                        if (!SendCreateUserResponse(ready_fd, epfd, registered))
                                            throw std::runtime_error("Failed to send registration response");
                                        break;
                                    }
                                    case ClientCommandType::LoginRequest:
                                    {
                                        const bool loggedIn = HandleLoginRequest(parsed);
                                        clientSession& session = sessions.at(ready_fd);
                                        session.loggedIn = loggedIn;
                                        session.account = loggedIn ? parsed.login.account : std::string();
                                        session.roomId = loggedIn ? DefaultChatRoomId : 0;
                                        session.nickname.clear();
                                        session.download.reset();
                                        if (!SendUserLoginResponse(ready_fd, epfd, loggedIn))
                                            throw std::runtime_error("Failed to send login response");
                                        break;
                                    }
                                    case ClientCommandType::GroupChatRequest:
                                    {
                                        if (!HandleChatRequest(ready_fd, epfd, parsed))
                                            std::cout << "Invalid chat request from fd = " << ready_fd << std::endl;
                                        break;
                                    }
                                    case ClientCommandType::SelfInformationRequest:
                                    {
                                        UserProfile profile;
                                        const bool succeeded = HandleQueryRequest(ready_fd, parsed, profile);
                                        if (!SendSelfInformationResponse(ready_fd, epfd, succeeded, profile))
                                            throw std::runtime_error("Failed to send self information response");
                                        break;
                                    }
                                    case ClientCommandType::FileUploadRequest:
                                    case ClientCommandType::FileChunk:
                                    case ClientCommandType::FileUploadComplete:
                                    case ClientCommandType::FileUploadCancel:
                                    {
                                        const FileUploadOperation operation = static_cast<FileUploadOperation>(
                                            GetClientMessageOperation(parsed.header.type));
                                        FileTransferResult fileResult;
                                        const bool cancelDownload = parsed.header.type == ClientCommandType::FileUploadCancel &&
                                            IsFileDownloadTask(ready_fd, parsed.fileCancel.transferId);
                                        const bool succeeded = cancelDownload
                                            ? HandleFileDownLoadRequest(ready_fd, FileDownloadOperation::Cancel, parsed, fileResult)
                                            : HandleFileSendRequest(ready_fd, operation, parsed, fileResult);
                                        if (!succeeded)
                                            std::cout << "File transfer request from fd = " << ready_fd
                                                      << " failed: " << fileResult.errorMessage << std::endl;
                                        if (!SendFileTransferResult(ready_fd, epfd,
                                            parsed.header.type, succeeded, fileResult))
                                            throw std::runtime_error("Failed to send file upload response");
                                        break;
                                    }
                                    case ClientCommandType::FileDownloadRequest:
                                    {
                                        FileTransferResult fileResult;
                                        const bool succeeded = HandleFileDownLoadRequest(ready_fd,
                                            FileDownloadOperation::Request, parsed, fileResult);
                                        if (!SendFileDownloadResponse(ready_fd, epfd, succeeded, fileResult))
                                            throw std::runtime_error("Failed to send file download response");
                                        break;
                                    }
                                    case ClientCommandType::FileDownloadChunk:
                                    case ClientCommandType::FileDownloadComplete:
                                        throw std::runtime_error("Unexpected server-only download message");
                                    }
                                }
                                continue;
                            }
                            catch (const std::runtime_error& error)
                            {
                                std::cout << "Client fd = " << ready_fd << " error: " << error.what() << std::endl << std::flush;
                                epoll_ctl(epfd, EPOLL_CTL_DEL, ready_fd,nullptr);
                                close(ready_fd);
                                sessions.erase(ready_fd);
                                continue;
                            }
                        }
                    }
                }
            }
        }
        close(epfd);
        close(server_socket);
        return 0;
    }
}//namespace
int main(int argc, char* argv[])
{
    std::uint16_t port = defaultPort;
    if (argc > 2)
    {
        std::cerr << "Usage: " << argv[0] << " [port]" << std::endl;
        return 1;
    }

    if (argc == 2)
    {
        const std::string input = argv[1];
        unsigned int value = 0;
        if (input.empty())
        {
            std::cerr << "Port must be a number from 1 to 65535." << std::endl;
            return 1;
        }

        for (char ch : input)
        {
            if (ch < '0' || ch > '9')
            {
                std::cerr << "Port must be a number from 1 to 65535." << std::endl;
                return 1;
            }
            value = value * 10 + static_cast<unsigned int>(ch - '0');
            if (value > 65535)
            {
                std::cerr << "Port must be a number from 1 to 65535." << std::endl;
                return 1;
            }
        }
        if (value == 0)
        {
            std::cerr << "Port must be a number from 1 to 65535." << std::endl;
            return 1;
        }
        port = static_cast<std::uint16_t>(value);
    }

    const char* storageDir = "filedata";
    if (mkdir(storageDir, 0750) == -1)
    {
        if (errno != EEXIST)
        {
            std::perror("mkdir filedata");
            return 1;
        }

        struct stat info{};
        if (stat(storageDir, &info) == -1)
        {
            std::perror("stat filedata");
            return 1;
        }
        if (!S_ISDIR(info.st_mode))
        {
            std::cerr << storageDir << " already exists but is not a directory." << std::endl;
            return 1;
        }
    }

    std::cout << "File storage directory: " << storageDir << std::endl;
    return run_server(port);
}

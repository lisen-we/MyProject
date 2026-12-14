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
#include <chrono>
#include <memory>
#include <fcntl.h>
#include <sodium.h>
#include "HandleClientMessage.h"
#include "SendServerMessage.h"
namespace
{
    constexpr int maxClientCount = 100;
    constexpr std::uint16_t defaultPort = 9527;
    using Clock = std::chrono::steady_clock;
    struct StreamUpload
    {
        int controlFd = -1;
        int dataFd = -1;
        int fileFd = -1;
        std::weak_ptr<int> identity;
        std::uint64_t fileId = 0;
        std::uint64_t transferId = 0;
        std::uint64_t size = 0;
        std::uint64_t received = 0;
        std::string account;
        std::uint32_t roomId = 0;
        std::array<unsigned char, 16> token{};
        Clock::time_point deadline;
        ~StreamUpload() { if (fileFd >= 0) close(fileFd); }
    };
    struct DataConnection
    {
        std::array<unsigned char, 24> header{};
        std::size_t headerSize = 0;
        std::shared_ptr<StreamUpload> upload;
        Clock::time_point deadline;
    };
    std::unordered_map<std::uint64_t, std::shared_ptr<StreamUpload>> streamUploads;
    std::unordered_map<int, DataConnection> dataConnections;

    bool OwnerAlive(const StreamUpload& upload)
    {
        const auto session = sessions.find(upload.controlFd);
        const auto identity = upload.identity.lock();
        return identity && session != sessions.end() && session->second.identity == identity && session->second.loggedIn;
    }

    void CloseDataConnection(int fd, int epfd)
    {
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
        close(fd);
        dataConnections.erase(fd);
    }

    bool CancelStream(const std::shared_ptr<StreamUpload>& upload, int epfd, const std::string& error, bool notify)
    {
        if (upload->dataFd >= 0)
        {
            const int fd = upload->dataFd;
            upload->dataFd = -1;
            CloseDataConnection(fd, epfd);
        }
        const bool alive = OwnerAlive(*upload);
        if (alive)
        {
            if (notify)
            {
                FileTransferResult failed;
                failed.fileId = upload->fileId;
                failed.transferId = upload->transferId;
                failed.nextOffset = upload->received;
                failed.errorMessage = error;
                if (!SendFileTransferResult(upload->controlFd, epfd, ClientCommandType::FileUploadComplete, false, failed))
                {
                    epoll_ctl(epfd, EPOLL_CTL_DEL, upload->controlFd, nullptr);
                    close(upload->controlFd);
                    sessions.erase(upload->controlFd);
                }
            }
        }
        const bool removed = CancelStreamUploadRecord(upload->account, upload->roomId, upload->transferId);
        streamUploads.erase(upload->transferId);
        return removed;
    }

    std::uint64_t ReadStreamId(const unsigned char* bytes)
    {
        std::uint64_t value = 0;
        for (int i = 0; i < 8; ++i) value = (value << 8) | bytes[i];
        return value;
    }

    void HandleDataConnection(int fd, int epfd)
    {
        auto found = dataConnections.find(fd);
        if (found == dataConnections.end()) return;
        DataConnection& connection = found->second;
        if (!connection.upload)
        {
            const ssize_t count = recv(fd, connection.header.data() + connection.headerSize,
                connection.header.size() - connection.headerSize, MSG_DONTWAIT);
            if (count == 0 || (count < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK))
            { CloseDataConnection(fd, epfd); return; }
            if (count < 0) return;
            connection.headerSize += static_cast<std::size_t>(count);
            if (connection.headerSize != connection.header.size()) return;
            const auto task = streamUploads.find(ReadStreamId(connection.header.data()));
            if (task == streamUploads.end() || task->second->dataFd >= 0 ||
                !OwnerAlive(*task->second) || Clock::now() >= task->second->deadline ||
                sodium_memcmp(connection.header.data() + 8, task->second->token.data(), 16) != 0)
            { CloseDataConnection(fd, epfd); return; }
            connection.upload = task->second;
            auto upload = connection.upload;
            upload->dataFd = fd;
            upload->token.fill(0);
            const std::string path = "filedata/" + std::to_string(upload->fileId) + ".part";
            upload->fileFd = open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            struct stat info{};
            if (upload->fileFd < 0 || fstat(upload->fileFd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size != 0)
            { CancelStream(upload, epfd, "Could not open upload file", true); return; }
            upload->deadline = Clock::now() + std::chrono::seconds(30);
        }
        auto upload = connection.upload;
        if (!OwnerAlive(*upload)) { CancelStream(upload, epfd, "Control connection closed", false); return; }
        char buffer[64 * 1024];
        const ssize_t count = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (count < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return;
            CancelStream(upload, epfd, "Data connection failed", true); return;
        }
        if (count == 0)
        {
            if (upload->received != upload->size)
            { CancelStream(upload, epfd, "Data connection closed before upload completed", true); return; }
            const int closeResult = close(upload->fileFd);
            upload->fileFd = -1;
            if (closeResult != 0)
            { CancelStream(upload, epfd, "Could not close upload file", true); return; }
            FileTransferResult result;
            const bool succeeded = CompleteStreamUpload(upload->controlFd, upload->transferId, upload->size, result);
            if (!SendFileTransferResult(upload->controlFd, epfd, ClientCommandType::FileUploadComplete, succeeded, result))
            {
                epoll_ctl(epfd, EPOLL_CTL_DEL, upload->controlFd, nullptr);
                close(upload->controlFd);
                sessions.erase(upload->controlFd);
            }
            upload->dataFd = -1;
            CloseDataConnection(fd, epfd);
            streamUploads.erase(upload->transferId);
            return;
        }
        if (static_cast<std::uint64_t>(count) > upload->size - upload->received)
        { CancelStream(upload, epfd, "Upload exceeds declared file size", true); return; }
        std::size_t written = 0;
        while (written < static_cast<std::size_t>(count))
        {
            const ssize_t amount = write(upload->fileFd, buffer + written, static_cast<std::size_t>(count) - written);
            if (amount > 0) written += static_cast<std::size_t>(amount);
            else if (amount < 0 && errno == EINTR) continue;
            else { CancelStream(upload, epfd, "Could not write upload file", true); return; }
        }
        upload->received += static_cast<std::uint64_t>(count);
        upload->deadline = Clock::now() + std::chrono::seconds(30);
    }
    // 注册响应使用 7 字节消息头，正文 1 字节：1 成功，0 失败。

    int run_server(std::uint16_t port, std::uint16_t requestedDataPort)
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
        const int dataListener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (dataListener < 0)
        {
            std::perror("data socket");
            close(server_socket);
            return 1;
        }
        sockaddr_in dataAddress{};
        dataAddress.sin_family = AF_INET;
        dataAddress.sin_addr.s_addr = htonl(INADDR_ANY);
        dataAddress.sin_port = htons(requestedDataPort);
        socklen_t dataAddressLength = sizeof(dataAddress);
        if (bind(dataListener, reinterpret_cast<sockaddr*>(&dataAddress), sizeof(dataAddress)) != 0 ||
            listen(dataListener, maxClientCount) != 0 ||
            getsockname(dataListener, reinterpret_cast<sockaddr*>(&dataAddress), &dataAddressLength) != 0 ||
            sodium_init() < 0)
        {
            std::perror("data listener");
            close(dataListener);
            close(server_socket);
            return 1;
        }
        const std::uint16_t dataPort = ntohs(dataAddress.sin_port);
        std::cout << "Server listening on port " << port << std::endl;
        //epoll逻辑
        epoll_event listen_event{};
        const int epfd = epoll_create1(EPOLL_CLOEXEC);

        if (epfd < 0)
        {
            std::perror("epoll_create1");
            close(dataListener);
            close(server_socket);
            return 1;
        }

        listen_event.data.fd = server_socket;
        listen_event.events = EPOLLIN; //默认使用水平触发
        //把 server_socket 加入 epfd 的监听集合，监听规则由 listen_event.events 指定
        epoll_ctl(epfd, EPOLL_CTL_ADD, server_socket, &listen_event);
        epoll_event dataEvent{};
        dataEvent.data.fd = dataListener;
        dataEvent.events = EPOLLIN;
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, dataListener, &dataEvent) != 0)
        {
            std::perror("epoll data listener");
            close(epfd);
            close(dataListener);
            close(server_socket);
            return 1;
        }
        std::cout << "File data port: " << dataPort << std::endl;
        //events 用于接收本次哪些对象就绪了
        std::array<epoll_event, 100> events{};
        while (true)
        {
            const int count = epoll_wait(epfd, events.data(), static_cast<int>(events.size()), 1000);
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
                    if (ready_fd == dataListener)
                    {
                        const int fd = accept4(dataListener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                        if (fd < 0) continue;
                        if (dataConnections.size() >= 100) { close(fd); continue; }
                        epoll_event event{};
                        event.data.fd = fd;
                        event.events = EPOLLIN | EPOLLRDHUP;
                        if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &event) != 0) { close(fd); continue; }
                        DataConnection connection;
                        connection.deadline = Clock::now() + std::chrono::seconds(30);
                        dataConnections.emplace(fd, std::move(connection));
                    }
                    else if (dataConnections.find(ready_fd) != dataConnections.end())
                    {
                        HandleDataConnection(ready_fd, epfd);
                    }
                    else if (ready_fd == server_socket)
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
                                        std::vector<std::shared_ptr<StreamUpload>> oldUploads;
                                        for (const auto& entry : streamUploads)
                                            if (entry.second->controlFd == ready_fd && OwnerAlive(*entry.second)) oldUploads.push_back(entry.second);
                                        for (const auto& upload : oldUploads) CancelStream(upload, epfd, "Session changed", false);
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
                                        const std::uint64_t requestedId = parsed.header.type == ClientCommandType::FileChunk
                                            ? parsed.fileChunk.transferId : parsed.header.type == ClientCommandType::FileUploadComplete
                                            ? parsed.fileUploadComplete.transferId : parsed.fileCancel.transferId;
                                        const auto streamed = streamUploads.find(requestedId);
                                        if (parsed.header.type != ClientCommandType::FileUploadRequest && streamed != streamUploads.end())
                                        {
                                            auto task = streamed->second;
                                            if (parsed.header.type == ClientCommandType::FileUploadCancel && task->controlFd == ready_fd && OwnerAlive(*task))
                                            {
                                                FileTransferResult cancelResult;
                                                cancelResult.fileId = task->fileId;
                                                cancelResult.transferId = task->transferId;
                                                cancelResult.nextOffset = task->received;
                                                const bool cancelled = CancelStream(task, epfd, "Cancelled", false);
                                                if (!cancelled) cancelResult.errorMessage = "Could not clean up upload";
                                                if (!SendFileTransferResult(ready_fd, epfd, parsed.header.type, cancelled, cancelResult))
                                                    throw std::runtime_error("Failed to send cancellation response");
                                            }
                                            else
                                            {
                                                FileTransferResult denied;
                                                denied.transferId = requestedId;
                                                denied.errorMessage = "Stream upload is active";
                                                if (!SendFileTransferResult(ready_fd, epfd, parsed.header.type, false, denied))
                                                    throw std::runtime_error("Failed to send upload response");
                                            }
                                            break;
                                        }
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
                                    case ClientCommandType::StreamUploadRequest:
                                    {
                                        FileTransferResult result;
                                        bool hasTask = false;
                                        for (const auto& entry : streamUploads)
                                            if (entry.second->controlFd == ready_fd && OwnerAlive(*entry.second)) hasTask = true;
                                        bool succeeded = false;
                                        std::array<unsigned char, 16> token{};
                                        if (hasTask) result.errorMessage = "An upload is already active";
                                        else if (streamUploads.size() >= 100) result.errorMessage = "Too many active stream uploads";
                                        else succeeded = HandleFileSendRequest(ready_fd, FileUploadOperation::Create, parsed, result);
                                        if (succeeded)
                                        {
                                            randombytes_buf(token.data(), token.size());
                                            std::shared_ptr<StreamUpload> task(new StreamUpload);
                                            task->controlFd = ready_fd;
                                            task->identity = sessions.at(ready_fd).identity;
                                            task->account = sessions.at(ready_fd).account;
                                            task->roomId = sessions.at(ready_fd).roomId;
                                            task->fileId = result.fileId;
                                            task->transferId = result.transferId;
                                            task->size = parsed.fileUpload.fileSize;
                                            task->token = token;
                                            task->deadline = Clock::now() + std::chrono::seconds(30);
                                            streamUploads.emplace(task->transferId, task);
                                        }
                                        if (!SendStreamUploadResponse(ready_fd, epfd, succeeded, result,
                                            succeeded ? dataPort : 0, token))
                                            throw std::runtime_error("Failed to send stream upload response");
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
            const auto now = Clock::now();
            std::vector<std::shared_ptr<StreamUpload>> expired;
            for (const auto& entry : streamUploads)
                if (!OwnerAlive(*entry.second) || now >= entry.second->deadline) expired.push_back(entry.second);
            for (const auto& upload : expired) CancelStream(upload, epfd, "Upload connection timed out", true);
            std::vector<int> unbound;
            for (const auto& entry : dataConnections)
                if (!entry.second.upload && now >= entry.second.deadline) unbound.push_back(entry.first);
            for (int fd : unbound) CloseDataConnection(fd, epfd);
        }
        while (!streamUploads.empty()) CancelStream(streamUploads.begin()->second, epfd, "Server stopped", false);
        while (!dataConnections.empty()) CloseDataConnection(dataConnections.begin()->first, epfd);
        close(epfd);
        close(dataListener);
        close(server_socket);
        return 0;
    }
}//namespace
int main(int argc, char* argv[])
{
    std::uint16_t port = defaultPort;
    std::uint16_t dataPort = 0;
    if (argc > 3)
    {
        std::cerr << "Usage: " << argv[0] << " [control_port] [data_port]" << std::endl;
        return 1;
    }

    for (int index = 1; index < argc; ++index)
    {
        const std::string input = argv[index];
        unsigned int value = 0;
        if (input.empty())
        {
            std::cerr << "Control port must be 1 to 65535; data port may be 0 to 65535." << std::endl;
            return 1;
        }

        for (char ch : input)
        {
            if (ch < '0' || ch > '9')
            {
                std::cerr << "Control port must be 1 to 65535; data port may be 0 to 65535." << std::endl;
                return 1;
            }
            value = value * 10 + static_cast<unsigned int>(ch - '0');
            if (value > 65535)
            {
                std::cerr << "Control port must be 1 to 65535; data port may be 0 to 65535." << std::endl;
                return 1;
            }
        }
        if (value == 0 && index == 1)
        {
            std::cerr << "Control port must be 1 to 65535; data port may be 0 to 65535." << std::endl;
            return 1;
        }
        if (index == 1) port = static_cast<std::uint16_t>(value);
        else dataPort = static_cast<std::uint16_t>(value);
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
    return run_server(port, dataPort);
}

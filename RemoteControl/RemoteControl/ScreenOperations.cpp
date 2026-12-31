#include "pch.h"
#include "ScreenOperations.h"
#include "ServerSocket.h"
#include <atlimage.h>

namespace
{
    class ScreenDeviceContext
    {
    public:
        ScreenDeviceContext() : m_handle(::GetDC(nullptr)) {}
        ~ScreenDeviceContext()
        {
            if (m_handle != nullptr)
            {
                ::ReleaseDC(nullptr, m_handle);
            }
        }
        ScreenDeviceContext(const ScreenDeviceContext&) = delete;
        ScreenDeviceContext& operator=(const ScreenDeviceContext&) = delete;
        HDC get() const { return m_handle; }

    private:
        HDC m_handle;
    };

    class ImageDeviceContext
    {
    public:
        explicit ImageDeviceContext(CImage& image) : m_image(image), m_handle(image.GetDC()) {}
        ~ImageDeviceContext()
        {
            if (m_handle != nullptr)
            {
                m_image.ReleaseDC();
            }
        }
        ImageDeviceContext(const ImageDeviceContext&) = delete;
        ImageDeviceContext& operator=(const ImageDeviceContext&) = delete;
        HDC get() const { return m_handle; }

    private:
        CImage& m_image;
        HDC m_handle;
    };

    class StreamHandle
    {
    public:
        explicit StreamHandle(IStream* stream) : m_stream(stream) {}
        ~StreamHandle()
        {
            if (m_stream != nullptr)
            {
                m_stream->Release();
            }
        }
        StreamHandle(const StreamHandle&) = delete;
        StreamHandle& operator=(const StreamHandle&) = delete;
        IStream* get() const { return m_stream; }

    private:
        IStream* m_stream;
    };

    DWORD LastScreenError()
    {
        const DWORD error = GetLastError();
        return error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error;
    }

    DWORD StreamError(HRESULT result)
    {
        if (result == E_OUTOFMEMORY)
        {
            return ERROR_NOT_ENOUGH_MEMORY;
        }
        if (HRESULT_FACILITY(result) == FACILITY_WIN32 && HRESULT_CODE(result) != 0)
        {
            return HRESULT_CODE(result);
        }
        return ERROR_GEN_FAILURE;
    }

    bool SendScreenPayload(const std::string& payload)
    {
        return CServerSocket::getInstance()->Send(Cpacket(PacketCommand::ScreenCapture,
            reinterpret_cast<const BYTE*>(payload.data()), payload.size()));
    }

    int SendScreenError(DWORD error)
    {
        const std::string payload = "{\"ok\":false,\"error\":" +
            std::to_string(error) + "}";
        return SendScreenPayload(payload) ? 0 : -1;
    }

    bool CapturePrimaryScreen(CImage& image, int& width, int& height, DWORD& error)
    {
        SetLastError(ERROR_SUCCESS);
        ScreenDeviceContext screen;
        if (screen.get() == nullptr)
        {
            error = LastScreenError();
            return false;
        }

        width = GetDeviceCaps(screen.get(), HORZRES);
        height = GetDeviceCaps(screen.get(), VERTRES);
        if (width <= 0 || height <= 0)
        {
            error = ERROR_INVALID_DATA;
            return false;
        }

        SetLastError(ERROR_SUCCESS);
        if (!image.Create(width, height, 24))
        {
            error = LastScreenError();
            return false;
        }

        SetLastError(ERROR_SUCCESS);
        ImageDeviceContext target(image);
        if (target.get() == nullptr)
        {
            error = LastScreenError();
            return false;
        }

        SetLastError(ERROR_SUCCESS);
        if (!BitBlt(target.get(), 0, 0, width, height, screen.get(), 0, 0, SRCCOPY))
        {
            error = LastScreenError();
            return false;
        }
        return true;
    }
}

int SendScreen(const Cpacket& request)
{
    if (!request.strData.empty())
    {
        return SendScreenError(ERROR_INVALID_PARAMETER);
    }

    CImage image;
    int width = 0;
    int height = 0;
    DWORD error = ERROR_SUCCESS;
    if (!CapturePrimaryScreen(image, width, height, error))
    {
        return SendScreenError(error);
    }

    IStream* raw = nullptr;
    //创建内存流raw
    HRESULT result = CreateStreamOnHGlobal(nullptr, TRUE, &raw);
    if (FAILED(result))
    {
        return SendScreenError(StreamError(result));
    }
    //使用自定义的StreamHandle类来管理Istream流的生命周期
    StreamHandle stream(raw);
    //图片编码为PNG字节，并写入到stream内存流中
    result = image.Save(stream.get(), Gdiplus::ImageFormatPNG);
    if (FAILED(result))
    {
        return SendScreenError(StreamError(result));
    }
    //查询流的信息，stat方法返回的信息是STATSTG结构体
    STATSTG statistics{};
    result = stream.get()->Stat(&statistics, STATFLAG_NONAME);
    if (FAILED(result))
    {
        return SendScreenError(StreamError(result));
    }
    ULONGLONG remaining = statistics.cbSize.QuadPart;
    if (remaining == 0)
    {
        return SendScreenError(ERROR_INVALID_DATA);
    }

    LARGE_INTEGER start{};
    //Seek的作用是移动流中的字节偏移量，STREAM_SEEK_SET表示移动到流的开头
    result = stream.get()->Seek(start, STREAM_SEEK_SET, nullptr);
    if (FAILED(result))
    {
        return SendScreenError(StreamError(result));
    }

    const std::string status = "{\"ok\":true,\"format\":\"png\",\"size\":\"" +
        std::to_string(remaining) + "\",\"width\":" + std::to_string(width) +
        ",\"height\":" + std::to_string(height) + "}";
    if (!SendScreenPayload(status))
    {
        return -1;
    }
    //每次最多读取65536字节的长度
    BYTE buffer[64 * 1024];
    while (remaining != 0)
    {
        //读取的长度为缓冲区大小和剩余流长度中的较小值
        const ULONG requested = static_cast<ULONG>(
            remaining < sizeof(buffer) ? remaining : sizeof(buffer));
        ULONG received = 0;
        //从字节流中读取requested长度的数据，received表示实际读取到的长度
        result = stream.get()->Read(buffer, requested, &received);
        if (FAILED(result) || received == 0 || received > requested)
        {
            return -1;
        }
        if (!CServerSocket::getInstance()->Send(
                Cpacket(PacketCommand::ScreenCapture, buffer, received)))
        {
            return -1;
        }
        remaining -= received;
    }
    return CServerSocket::getInstance()->Send(
        Cpacket(PacketCommand::ScreenCapture, nullptr, 0)) ? 0 : -1;
}

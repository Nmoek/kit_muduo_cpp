/**
 * @file tcp_connection.h
 * @brief tcp连接
 * @author Kewin Li
 * @version 1.0
 * @date 2025-05-23 21:26:40
 * @copyright Copyright (c) 2025 Kewin Li
 */
#ifndef __KIT_TCP_CONNECTION_H__
#define __KIT_TCP_CONNECTION_H__

#include "base/noncopyable.h"
#include "net/call_backs.h"
#include "base/time_stamp.h"
#include "net/buffer.h"
#include "net/inet_address.h"
#include "net/socket.h"

#include <memory>
#include <string>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace kit_muduo {

class EventLoop;
class Channel;
class InetAddress;
class Buffer;

/*
    TcpServer ==> 新用户连接 ==> 获取到connFd
    ==> 封装Channel ==> EventLoop ==>  Poller ==> 调用Channel回调
*/
class TcpConnection: Noncopyable, public std::enable_shared_from_this<TcpConnection>
{
public:
    TcpConnection(EventLoop *loop, const std::string &name, int32_t sockfd, const InetAddress &peerAddr, const InetAddress &localAddr);

    virtual ~TcpConnection();

    EventLoop *getLoop() const { return _subLoop; }
    std::string name() const { return _name; }

    bool connected() const { return _state == kConnected; }

    void setConnectionCallback(const ConnectionCb &cb) { _connectionCallback = std::move(cb); }

    void setMessageCallback(const MessageCb &cb) { _messageCallback = std::move(cb); }

    void setWriteCompleteCallback(const WriteCompleteCb &cb) { _writeCompleteCallback = std::move(cb); }

    void setCloseCallback(const CloseCb &cb) { _closeCallback = std::move(cb); }


    void setHighWaterMarkCallback(const HighWaterMarkCb &cb) { _highWaterMarkCallback = std::move(cb); }

    void send(const std::string& buf);

    void send(const std::vector<char>& buf);
    void send(const std::vector<uint8_t>& buf);

    /**
     * @brief 发送一段连续内存
     *
     * 所属 loop 线程内调用：直接写出，未写完的部分追加到输出缓冲，不做额外拷贝。
     * 跨线程调用：先拷贝一份再投递到所属 loop，返回后调用方即可释放或改写 data。
     *
     * @param data 数据起始地址
     * @param len 字节数
     */
    void send(const void* data, size_t len);

    void shutdown();
    void forceClose();
    void stopRead();
    void startRead();

    void connectEstablished();
    void connectDestroyed();

    const InetAddress& peerAddr() const { return _peerAddr; }
    int32_t fd() const { return _socket->fd(); }

    void setContext(std::shared_ptr<void> data) { _context = data; }
    std::shared_ptr<void> getContext() const
    { return _context; }

protected:
    enum State {kDisconnected, kConnecting, kConnected, kDisconnecting};

    // 传输扩展点均在连接所属 EventLoop 中执行；公共生命周期仍由基类管理。
    virtual void establishTransport();
    virtual void handleRead(TimeStamp receiveTime);
    virtual void handleWrite();
    virtual void sendInLoop(const void* message, size_t len);
    virtual void shutdownInLoop();
    virtual void closeTransport() {}
    virtual void onSocketError(int) {}

    void notifyConnected();
    void notifyMessage(TimeStamp receive_time);
    void notifyWriteComplete();
    void handleClose();

private:
    void handleError();
    void sendInLoop(const std::string message);
    
    void sendInLoop(const std::vector<char> message);
    void sendInLoop(const std::vector<uint8_t> message);

private:
    /// @brief 一定是子事件循环
    EventLoop *_subLoop;
    std::string _name;
    bool _reading;

    std::unique_ptr<Socket> _socket;

    const InetAddress _peerAddr;
    const InetAddress _localAddr;

    ConnectionCb _connectionCallback;
    MessageCb _messageCallback;
    WriteCompleteCb _writeCompleteCallback;
    CloseCb _closeCallback;

    size_t _highWaterMark;
    HighWaterMarkCb _highWaterMarkCallback;

    std::mutex _mutex;

    std::shared_ptr<void> _context;
    bool connection_notified_{false};
    bool channel_removed_{false};

protected:
    // 派生传输仅在连接所属 EventLoop 中操作共享状态、Channel 和 Buffer。
    std::atomic_int _state;
    std::unique_ptr<Channel> _channel;
    Buffer _inputBuffer;
    Buffer _outputBuffer;

};


}   // kit_muduo
#endif

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>

#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <functional>
#include <map>

#pragma comment(lib, "ws2_32.lib")

// Forward declaration
class SimpleTCPServer;

// Command handler type
using CommandHandler = std::function<void(SOCKET client, const std::string& command, const std::string& params)>;

class SimpleTCPServer {
public:
    SimpleTCPServer(int port);
    ~SimpleTCPServer();

    bool start();
    void stop();

    void broadcastWeight(double weight, const std::string& unit, bool stable);
    void broadcastStatus(const std::string& status);
    void broadcastError(const std::string& error);
    void sendToClient(SOCKET client, const std::string& message);
    void broadcast(const std::string& message); 

    // Set command handler
    void setCommandHandler(CommandHandler handler) { m_commandHandler = handler; }

private:
    void run();
    void handleClient(SOCKET clientSocket);
    std::string readLine(SOCKET client);

    int m_port;
    SOCKET m_listenSocket;
    std::atomic<bool> m_running;
    std::thread m_thread;
    std::mutex m_mutex;
    std::vector<SOCKET> m_clients;
    CommandHandler m_commandHandler;
};
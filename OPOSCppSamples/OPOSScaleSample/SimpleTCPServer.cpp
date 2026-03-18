#include "SimpleTCPServer.h"
#include <iostream>
#include <sstream>
#include <ctime>
#include <algorithm>
#include <cstring>

SimpleTCPServer::SimpleTCPServer(int port)
    : m_port(port)
    , m_listenSocket(INVALID_SOCKET)
    , m_running(false)
{
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
}

SimpleTCPServer::~SimpleTCPServer() {
    stop();
    WSACleanup();
}

bool SimpleTCPServer::start() {
    m_listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listenSocket == INVALID_SOCKET) {
        std::cerr << "Socket creation failed" << std::endl;
        return false;
    }

    // Allow address reuse
    int opt = 1;
    setsockopt(m_listenSocket, SOL_SOCKET, SO_REUSEADDR, (char*)&opt, sizeof(opt));

    sockaddr_in serverAddr;
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_addr.s_addr = INADDR_ANY;
    serverAddr.sin_port = htons(m_port);

    if (bind(m_listenSocket, (sockaddr*)&serverAddr, sizeof(serverAddr)) == SOCKET_ERROR) {
        std::cerr << "Bind failed" << std::endl;
        closesocket(m_listenSocket);
        return false;
    }

    if (listen(m_listenSocket, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "Listen failed" << std::endl;
        closesocket(m_listenSocket);
        return false;
    }

    m_running = true;
    m_thread = std::thread(&SimpleTCPServer::run, this);

    std::cout << "TCP Server started on port " << m_port << std::endl;
    return true;
}

void SimpleTCPServer::stop() {
    m_running = false;
    closesocket(m_listenSocket);
    if (m_thread.joinable()) {
        m_thread.join();
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    for (SOCKET client : m_clients) {
        closesocket(client);
    }
    m_clients.clear();
}

void SimpleTCPServer::run() {
    fd_set readSet;
    timeval timeout;

    while (m_running) {
        FD_ZERO(&readSet);
        FD_SET(m_listenSocket, &readSet);

        timeout.tv_sec = 0;
        timeout.tv_usec = 100000; // 100ms

        if (select(0, &readSet, nullptr, nullptr, &timeout) > 0) {
            if (FD_ISSET(m_listenSocket, &readSet)) {
                SOCKET clientSocket = accept(m_listenSocket, nullptr, nullptr);
                if (clientSocket != INVALID_SOCKET) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_clients.push_back(clientSocket);
                    std::cout << "New client connected. Total: " << m_clients.size() << std::endl;

                    // Send welcome message
                    std::string welcome = "{\"type\":\"status\",\"message\":\"Connected to scale server\"}\n";
                    send(clientSocket, welcome.c_str(), welcome.length(), 0);

                    // Start handling client in separate thread
                    std::thread(&SimpleTCPServer::handleClient, this, clientSocket).detach();
                }
            }
        }
    }
}

void SimpleTCPServer::handleClient(SOCKET clientSocket) {
    while (m_running) {
        std::string line = readLine(clientSocket);
        if (line.empty()) {
            break;
        }

        std::cout << "Received from client: " << line << std::endl;

        // Call command handler if set
        if (m_commandHandler) {
            m_commandHandler(clientSocket, line, "");
        }
    }

    // Client disconnected
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = std::find(m_clients.begin(), m_clients.end(), clientSocket);
    if (it != m_clients.end()) {
        m_clients.erase(it);
        closesocket(clientSocket);
        std::cout << "Client disconnected. Total: " << m_clients.size() << std::endl;
    }
}

std::string SimpleTCPServer::readLine(SOCKET client) {
    std::string line;
    char ch;
    int result;

    while (m_running) {
        result = recv(client, &ch, 1, 0);
        if (result <= 0) {
            return "";
        }
        if (ch == '\n') {
            break;
        }
        if (ch != '\r') {
            line += ch;
        }
    }

    return line;
}

void SimpleTCPServer::sendToClient(SOCKET client, const std::string& message) {
    std::string msg = message + "\n";
    send(client, msg.c_str(), msg.length(), 0);
}

void SimpleTCPServer::broadcastWeight(double weight, const std::string& unit, bool stable) {
    std::lock_guard<std::mutex> lock(m_mutex);

    // Create JSON message
    std::ostringstream oss;
    oss << "{\"type\":\"weight\","
        << "\"value\":" << weight << ","
        << "\"unit\":\"" << unit << "\","
        << "\"stable\":" << (stable ? "true" : "false") << ","
        << "\"timestamp\":" << time(nullptr) << "}";

    std::string message = oss.str();

    for (auto it = m_clients.begin(); it != m_clients.end(); ) {
        std::string msg = message + "\n";
        int result = send(*it, msg.c_str(), msg.length(), 0);
        if (result == SOCKET_ERROR) {
            closesocket(*it);
            it = m_clients.erase(it);
        }
        else {
            ++it;
        }
    }
}

void SimpleTCPServer::broadcastStatus(const std::string& status) {
    std::lock_guard<std::mutex> lock(m_mutex);

    std::ostringstream oss;
    oss << "{\"type\":\"status\","
        << "\"message\":\"" << status << "\","
        << "\"timestamp\":" << time(nullptr) << "}";

    std::string message = oss.str();

    for (auto it = m_clients.begin(); it != m_clients.end(); ) {
        std::string msg = message + "\n";
        int result = send(*it, msg.c_str(), msg.length(), 0);
        if (result == SOCKET_ERROR) {
            closesocket(*it);
            it = m_clients.erase(it);
        }
        else {
            ++it;
        }
    }
}

void SimpleTCPServer::broadcast(const std::string& message) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_clients.begin(); it != m_clients.end(); ) {
        std::string msg = message + "\n";
        int result = send(*it, msg.c_str(), msg.length(), 0);
        if (result == SOCKET_ERROR) {
            closesocket(*it);
            it = m_clients.erase(it);
        }
        else {
            ++it;
        }
    }
}
void SimpleTCPServer::broadcastError(const std::string& error) {
    std::lock_guard<std::mutex> lock(m_mutex);

    std::ostringstream oss;
    oss << "{\"type\":\"error\","
        << "\"message\":\"" << error << "\","
        << "\"timestamp\":" << time(nullptr) << "}";

    std::string message = oss.str();

    for (auto it = m_clients.begin(); it != m_clients.end(); ) {
        std::string msg = message + "\n";
        int result = send(*it, msg.c_str(), msg.length(), 0);
        if (result == SOCKET_ERROR) {
            closesocket(*it);
            it = m_clients.erase(it);
        }
        else {
            ++it;
        }
    }
}
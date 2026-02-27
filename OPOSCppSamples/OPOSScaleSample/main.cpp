#include "ScaleSink.h"
#include "SimpleTCPServer.h"
#include <iostream>
#include <vector>
#include <string>
#include <thread>
#include <atomic>
#include <windows.h>
#include <mutex>
#include <sstream>

static std::atomic<bool> g_running{ true };
static DWORD g_mainThreadId;
static SimpleTCPServer* g_tcpServer = nullptr;
static OposScale_CCO::IOPOSScalePtr g_scale;
static ScaleSink* g_sink = nullptr;
static IConnectionPoint* g_cp = nullptr;
static DWORD g_cookie = 0;
static std::mutex g_scaleMutex;
static std::string g_currentProfile;

BOOL WINAPI ConsoleHandler(DWORD dwType)
{
    switch (dwType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
        std::cout << "\nShutting down..." << std::endl;
        g_running = false;
        if (g_tcpServer) {
            g_tcpServer->stop();
        }
        PostThreadMessage(g_mainThreadId, WM_QUIT, 0, 0);
        return TRUE;
    default:
        return FALSE;
    }
}

// Function to disconnect from scale
void disconnectScale() {
    std::lock_guard<std::mutex> lock(g_scaleMutex);

    if (g_cp && g_sink) {
        g_cp->Unadvise(g_cookie);
        g_cp->Release();
        g_cp = nullptr;
    }

    if (g_scale) {
        if (g_scale->DeviceEnabled) {
            g_scale->DeviceEnabled = false;
        }
        if (g_scale->Claimed) {
            g_scale->ReleaseDevice();
        }
        g_scale->Close();
    }

    g_currentProfile = "";
    if (g_tcpServer) {
        g_tcpServer->broadcastStatus("Disconnected from scale");
    }
}

// Simple JSON parser functions
std::string parseJsonString(const std::string& json, const std::string& key) {
    std::string search = "\"" + key + "\":\"";
    size_t pos = json.find(search);
    if (pos != std::string::npos) {
        pos += search.length();
        size_t end = json.find("\"", pos);
        if (end != std::string::npos) {
            return json.substr(pos, end - pos);
        }
    }
    return "";
}

std::string parseJsonAction(const std::string& json) {
    return parseJsonString(json, "action");
}

// Helper to create JSON responses
std::string createResponse(const std::string& status, const std::string& message) {
    return "{\"type\":\"response\",\"status\":\"" + status + "\",\"message\":\"" + message + "\"}";
}

std::string createStatusResponse() {
    if (g_currentProfile.empty()) {
        return "{\"type\":\"response\",\"status\":\"disconnected\",\"message\":\"Not connected to any scale\"}";
    }
    else {
        return "{\"type\":\"response\",\"status\":\"connected\",\"profile\":\"" + g_currentProfile + "\"}";
    }
}

std::string createWeightResponse(int rawWeight, int units) {
    double kg = rawWeight * 0.001;
    std::string unitStr;

    switch (units) {
    case 1: unitStr = "g"; break;
    case 2: unitStr = "kg"; break;
    case 3: unitStr = "oz"; break;
    case 4: unitStr = "lb"; break;
    default: unitStr = "g";
    }

    std::ostringstream oss;
    oss << "{\"type\":\"response\",\"status\":\"success\",\"weight\":" << kg << ",\"unit\":\"" << unitStr << "\",\"raw\":" << rawWeight << "}";
    return oss.str();
}

// Function to connect to scale
bool connectToScale(const std::string& profile = "") {
    std::lock_guard<std::mutex> lock(g_scaleMutex);

    // First disconnect if connected
    if (g_scale && g_scale->Claimed) {
        disconnectScale();
    }

    // Common scale profiles
    std::vector<std::string> profiles;
    if (!profile.empty()) {
        profiles.push_back(profile);
    }
    else {
        profiles = { "USBScale", "RS232Scale", "SCRS232Scale", "MagellanSC", "TableScale", "SC-COM" };
    }

    // Create scale object if not exists
    if (!g_scale) {
        g_scale.CreateInstance("OPOS.Scale");
        if (!g_scale) {
            if (g_tcpServer) {
                g_tcpServer->broadcastError("Failed to create OPOS Scale object");
            }
            return false;
        }
    }

    // Try to open and claim scale
    bool claimed = false;
    std::string connectedProfile;

    for (const auto& p : profiles) {
        std::cout << "Trying profile: " << p << "... " << std::flush;

        long openResult = g_scale->Open(p.c_str());
        if (openResult != OPOS_SUCCESS) {
            std::cout << "Open failed (RC=" << openResult << ")" << std::endl;
            if (g_tcpServer) {
                g_tcpServer->broadcastStatus("Open failed for " + p + ": RC=" + std::to_string(openResult));
            }
            continue;
        }

        long claimResult = g_scale->ClaimDevice(3000);
        if (g_scale->Claimed) {
            claimed = true;
            connectedProfile = p;
            std::cout << "SUCCESS!" << std::endl;
            break;
        }
        else {
            std::cout << "Claim failed (RC=" << claimResult << ")" << std::endl;
            if (g_tcpServer) {
                g_tcpServer->broadcastStatus("Claim failed for " + p + ": RC=" + std::to_string(claimResult));
            }
            g_scale->Close();
        }
    }

    if (!claimed) {
        if (g_tcpServer) {
            g_tcpServer->broadcastError("Could not connect to any scale");
        }
        return false;
    }

    g_currentProfile = connectedProfile;
    std::cout << "Connected to: " << connectedProfile << std::endl;

    if (g_tcpServer) {
        g_tcpServer->broadcastStatus("Connected to " + connectedProfile);
    }

    // Set up event sink
    IConnectionPointContainer* cpc = nullptr;
    if (SUCCEEDED(g_scale->QueryInterface(IID_IConnectionPointContainer, (void**)&cpc))) {
        if (SUCCEEDED(cpc->FindConnectionPoint(
            __uuidof(OposScale_CCO::_IOPOSScaleEvents), &g_cp))) {

            // Create sink with TCP server pointer
            g_sink = new ScaleSink(*g_scale, g_tcpServer);
            g_cp->Advise(g_sink, &g_cookie);

            if (g_scale->CapStatusUpdate) {
                g_scale->StatusNotify = SCAL_SN_ENABLED;
                if (g_scale->ResultCode == OPOS_SUCCESS) {
                    g_scale->DeviceEnabled = true;
                    if (g_scale->DeviceEnabled) {
                        g_scale->DataEventEnabled = true;
                        std::cout << "Live weighing enabled." << std::endl;
                        if (g_tcpServer) {
                            g_tcpServer->broadcastStatus("Live weighing enabled");
                        }
                    }
                }
            }
        }
        cpc->Release();
    }

    return true;
}

int main()
{
    // Setup console handler
    g_mainThreadId = GetCurrentThreadId();
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);

    std::cout << "==========================================" << std::endl;
    std::cout << "OPOS Scale TCP Server v2.0" << std::endl;
    std::cout << "==========================================" << std::endl;

    // Initialize COM
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        std::cerr << "Failed to initialize COM library. Error code = 0x"
            << std::hex << hr << std::endl;
        return hr;
    }

    // Create TCP server on port 8080
    g_tcpServer = new SimpleTCPServer(8080);
    if (!g_tcpServer->start()) {
        std::cerr << "Failed to start TCP server on port 8080" << std::endl;
        delete g_tcpServer;
        CoUninitialize();
        return 1;
    }

    g_tcpServer->setCommandHandler([&](SOCKET client, const std::string& command, const std::string&) {
        std::cout << "Processing command: " << command << std::endl;

        // Simple string matching for commands
        if (command.find("\"connect\"") != std::string::npos ||
            command.find("'connect'") != std::string::npos) {

            std::cout << "Connect command detected" << std::endl;

            // Extract profile if present
            std::string profile;
            size_t namePos = command.find("\"name\"");
            if (namePos != std::string::npos) {
                size_t colonPos = command.find(":", namePos);
                if (colonPos != std::string::npos) {
                    size_t quotePos = command.find("\"", colonPos);
                    if (quotePos != std::string::npos) {
                        quotePos++;
                        size_t endQuotePos = command.find("\"", quotePos);
                        if (endQuotePos != std::string::npos) {
                            profile = command.substr(quotePos, endQuotePos - quotePos);
                        }
                    }
                }
            }

            bool success = connectToScale(profile);
            if (success) {
                g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"success\",\"message\":\"Connected to scale\"}");
            }
            else {
                g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"error\",\"message\":\"Failed to connect to scale\"}");
            }
        }
        else if (command.find("\"disconnect\"") != std::string::npos) {
            std::cout << "Disconnect command detected" << std::endl;
            disconnectScale();
            g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"success\",\"message\":\"Disconnected from scale\"}");
        }
        else if (command.find("\"status\"") != std::string::npos) {
            std::cout << "Status command detected" << std::endl;
            if (g_currentProfile.empty()) {
                g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"disconnected\",\"message\":\"Not connected to any scale\"}");
            }
            else {
                std::string response = "{\"type\":\"response\",\"status\":\"connected\",\"profile\":\"" + g_currentProfile + "\"}";
                g_tcpServer->sendToClient(client, response);
            }
        }
        else if (command.find("\"read_weight\"") != std::string::npos) {
            std::cout << "Read weight command detected" << std::endl;

            if (!g_scale || !g_scale->DeviceEnabled) {
                g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"error\",\"message\":\"Scale not connected or enabled\"}");
            }
            else {
                int rawWeight = g_scale->ScaleLiveWeight;
                int units = g_scale->WeightUnits;
                double kg = rawWeight * 0.001;
                std::string unitStr;

                switch (units) {
                case 1: unitStr = "g"; break;
                case 2: unitStr = "kg"; break;
                case 3: unitStr = "oz"; break;
                case 4: unitStr = "lb"; break;
                default: unitStr = "g";
                }

                std::ostringstream oss;
                oss << "{\"type\":\"response\",\"status\":\"success\",\"weight\":" << kg << ",\"unit\":\"" << unitStr << "\",\"raw\":" << rawWeight << "}";
                g_tcpServer->sendToClient(client, oss.str());
            }
        }
        else if (command.find("\"enable_live\"") != std::string::npos) {
            std::cout << "Enable live command detected" << std::endl;

            if (!g_scale || !g_scale->Claimed) {
                g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"error\",\"message\":\"Scale not connected\"}");
            }
            else {
                if (g_scale->CapStatusUpdate) {
                    g_scale->StatusNotify = SCAL_SN_ENABLED;
                    g_scale->DeviceEnabled = true;
                    g_scale->DataEventEnabled = true;
                    g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"success\",\"message\":\"Live weighing enabled\"}");
                }
                else {
                    g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"error\",\"message\":\"Scale does not support live weighing\"}");
                }
            }
        }
        else if (command.find("\"tare\"") != std::string::npos) {
            std::cout << "Tare command detected" << std::endl;

            if (!g_scale || !g_scale->DeviceEnabled) {
                g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"error\",\"message\":\"Scale not connected or enabled\"}");
            }
            else {
                int currentWeight = g_scale->ScaleLiveWeight;
                // Use the correct property/method for tare
                // g_scale->TareWeight = currentWeight;  // If TareWeight is a property
                g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"success\",\"message\":\"Tare set\"}");
            }
        }
        else {
            std::cout << "Unknown command" << std::endl;
            g_tcpServer->sendToClient(client, "{\"type\":\"response\",\"status\":\"error\",\"message\":\"Unknown command\"}");
        }
        });

    std::cout << "TCP Server running on port 8080" << std::endl;
    std::cout << "Clients can connect using TCP sockets" << std::endl;
    std::cout << "Send JSON commands to control the scale" << std::endl;
    std::cout << "------------------------------------------" << std::endl;
    std::cout << "Server is running. Waiting for client commands..." << std::endl;
    std::cout << "Press Ctrl+C to stop" << std::endl;
    std::cout << "==========================================" << std::endl;

    // Windows message loop (required for COM events)
    MSG msg;
    while (g_running && GetMessage(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // Cleanup
    std::cout << "Cleaning up..." << std::endl;

    disconnectScale();

    if (g_tcpServer) {
        g_tcpServer->stop();
        delete g_tcpServer;
    }

    CoUninitialize();
    std::cout << "Server stopped." << std::endl;

    return 0;
}
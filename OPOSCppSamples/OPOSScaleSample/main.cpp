#include "ScaleSink.h"
#include "ScannerSink.h"
#include "SimpleTCPServer.h"
#include <iostream>
#include <vector>
#include <string>
#include <thread>
#include <atomic>
#include <windows.h>
#include <mutex>
#include <ocidl.h>
#include <sstream>

// ---------------------------------------------------------------------------
// Custom Windows messages posted to main thread (COM lives here)
// ---------------------------------------------------------------------------
#define WM_SCALE_CONNECT    (WM_USER + 1)
#define WM_SCALE_DISCONNECT (WM_USER + 2)
#define WM_SCALE_READ       (WM_USER + 3)
#define WM_SCALE_LIVE_ON    (WM_USER + 4)

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
static std::atomic<bool>  g_running{ true };
static DWORD              g_mainThreadId = 0;
static SimpleTCPServer* g_tcpServer = nullptr;

static OposScale_CCO::IOPOSScalePtr g_scale;
static ScaleSink* g_sink = nullptr;
static IConnectionPoint* g_cp = nullptr;
static DWORD              g_cookie = 0;
static std::string        g_currentProfile;

// Pending connect profile set by handler thread, read by main thread
static std::mutex         g_pendingMutex;
static std::string        g_pendingProfile;
static SOCKET             g_pendingClient = INVALID_SOCKET;

static OposScanner_CCO::IOPOSScannerPtr g_scanner;
static ScannerSink* g_scannerSink = nullptr;
static IConnectionPoint* g_scannerCp = nullptr;
static DWORD             g_scannerCookie = 0;
// ---------------------------------------------------------------------------
// Console ctrl handler
// ---------------------------------------------------------------------------
BOOL WINAPI ConsoleHandler(DWORD dwType)
{
    switch (dwType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
        std::cout << "\nShutting down..." << std::endl;
        g_running = false;
        PostThreadMessage(g_mainThreadId, WM_QUIT, 0, 0);
        return TRUE;
    default:
        return FALSE;
    }
}



void disconnectScanner()
{
    if (g_scannerCp && g_scannerSink) {
        g_scannerCp->Unadvise(g_scannerCookie);
        g_scannerCp->Release();
        g_scannerCp = nullptr;
        g_scannerCookie = 0;
    }
    if (g_scanner) {
        try {
            if (g_scanner->DeviceEnabled) g_scanner->DeviceEnabled = false;
            if (g_scanner->Claimed)       g_scanner->ReleaseDevice();
            g_scanner->Close();
        }
        catch (...) {}
    }
    std::cout << "Scanner disconnected." << std::endl;
}


bool connectScanner()
{
    std::cout << "Trying to Connecting Scale" << std::endl;
    HRESULT hr = g_scanner.CreateInstance("OPOS.Scanner");
    if (FAILED(hr)) {
        std::cout << "CreateInstance OPOS.Scanner failed: 0x"
            << std::hex << hr << std::dec << std::endl;
        return false;
    }

    long rc = g_scanner->Open("TableScanner");
    if (rc != OPOS_SUCCESS) {
        std::cout << "Scanner Open failed RC=" << rc << std::endl;
        return false;
    }

    g_scanner->ClaimDevice(1000);
    if (!g_scanner->Claimed) {
        std::cout << "Scanner claim failed" << std::endl;
        g_scanner->Close();
        return false;
    }

    g_scanner->DeviceEnabled = true;
    g_scanner->DataEventEnabled = true;
    g_scanner->DecodeData = true;

    IConnectionPointContainer* cpc = nullptr;
    if (g_scanner->QueryInterface(IID_IConnectionPointContainer, (void**)&cpc) == S_OK) {
        if (cpc->FindConnectionPoint(__uuidof(OposScanner_CCO::_IOPOSScannerEvents), &g_scannerCp) == S_OK) {
            g_scannerSink = new ScannerSink(*g_scanner, "TableScanner", g_tcpServer);
            g_scannerCp->Advise(g_scannerSink, &g_scannerCookie);
        }
        cpc->Release();
    }

    std::cout << "Scanner connected: TableScanner" << std::endl;
    if (g_tcpServer)
        g_tcpServer->broadcastStatus("Scanner ready");

    return true;
}

// ---------------------------------------------------------------------------
// Disconnect scale (call only from main thread)
// ---------------------------------------------------------------------------
void disconnectScale()
{
    if (g_cp && g_sink) {
        g_cp->Unadvise(g_cookie);
        g_cp->Release();
        g_cp = nullptr;
        g_cookie = 0;
    }

    if (g_scale) {
        try {
            if (g_scale->DeviceEnabled) g_scale->DeviceEnabled = false;
            if (g_scale->Claimed)       g_scale->ReleaseDevice();
            g_scale->Close();
        }
        catch (...) {}
    }

    g_currentProfile.clear();

    if (g_tcpServer)
        g_tcpServer->broadcastStatus("Disconnected from scale");

    std::cout << "Scale disconnected." << std::endl;
}

bool connectToScale(const std::string& profile, SOCKET replyClient)
{
    // Already connected — just reply success, don't disconnect/reconnect
    if (g_scale && g_scale->Claimed) {
        std::cout << "[connectToScale] Already connected: " << g_currentProfile << std::endl;
        if (g_tcpServer && replyClient != INVALID_SOCKET)
            g_tcpServer->sendToClient(replyClient,
                "{\"type\":\"response\",\"status\":\"success\","
                "\"message\":\"Connected to scale\",\"profile\":\"" + g_currentProfile + "\"}");
        return true;
    }

    // Create OPOS.Scale COM object (must be on same thread as CoInitialize)
    if (!g_scale) {
        std::cout << "[connectToScale] Creating OPOS.Scale COM instance..." << std::endl;
        HRESULT hr = g_scale.CreateInstance("OPOS.Scale");
        if (FAILED(hr)) {
            std::cout << "[connectToScale] CreateInstance OPOS.Scale FAILED: 0x"
                << std::hex << hr << std::dec << std::endl;
            if (g_tcpServer) {
                g_tcpServer->broadcastError("Failed to create OPOS Scale object");
                if (replyClient != INVALID_SOCKET)
                    g_tcpServer->sendToClient(replyClient,
                        "{\"type\":\"response\",\"status\":\"error\","
                        "\"message\":\"Failed to create OPOS COM object\"}");
            }
            return false;
        }
        std::cout << "[connectToScale] OPOS.Scale COM object created OK (hr=0x"
            << std::hex << hr << std::dec << ")" << std::endl;
    }
    else {
        std::cout << "[connectToScale] Reusing existing OPOS.Scale COM instance." << std::endl;
    }

    // Build profile list to try
    std::vector<std::string> profiles;
    if (!profile.empty()) {
        profiles.push_back(profile);
    }
    else {
        profiles = { "TableScale" };
    }
    std::cout << "[connectToScale] Will attempt " << profiles.size() << " profile(s)." << std::endl;

    // Try each profile
    bool claimed = false;
    for (const auto& p : profiles) {
        std::cout << "[connectToScale] Trying profile: '" << p << "'" << std::endl;
        try {
            long rc = g_scale->Open(p.c_str());
            std::cout << "[connectToScale]   Open('" << p << "') RC=" << rc
                << (rc == OPOS_SUCCESS ? " (OPOS_SUCCESS)" : " (FAILED)") << std::endl;
            if (rc != OPOS_SUCCESS) {
                continue;
            }

            std::cout << "[connectToScale]   Calling ClaimDevice(1000)..." << std::endl;
            g_scale->ClaimDevice(1000);
            if (g_scale->Claimed) {
                claimed = true;
                g_currentProfile = p;
                std::cout << "[connectToScale]   ClaimDevice SUCCESS for '" << p << "'" << std::endl;
                break;
            }
            else {
                std::cout << "[connectToScale]   ClaimDevice FAILED (device not claimed) for '" << p << "'" << std::endl;
                g_scale->Close();
            }
        }
        catch (_com_error& e) {
            std::cout << "[connectToScale]   COM error on profile '" << p << "': "
                << e.ErrorMessage() << " (hr=0x" << std::hex << e.Error() << std::dec << ")" << std::endl;
            try { g_scale->Close(); }
            catch (...) {
                std::cout << "[connectToScale]   (also failed to Close() cleanly after error)" << std::endl;
            }
        }
        catch (...) {
            std::cout << "[connectToScale]   Unknown non-COM exception on profile '" << p << "'" << std::endl;
            try { g_scale->Close(); }
            catch (...) {}
        }
    }

    if (!claimed) {
        std::cout << "[connectToScale] Failed to connect to any scale profile." << std::endl;
        if (g_tcpServer) {
            g_tcpServer->broadcastError("Could not connect to any scale profile");
            if (replyClient != INVALID_SOCKET)
                g_tcpServer->sendToClient(replyClient,
                    "{\"type\":\"response\",\"status\":\"error\","
                    "\"message\":\"Failed to connect to scale\"}");
        }
        return false;
    }

    std::cout << "[connectToScale] Connected to: " << g_currentProfile << std::endl;
    if (g_tcpServer)
        g_tcpServer->broadcastStatus("Connected to " + g_currentProfile);

    // ------------------------------------------------------------------
    // Setup event sink (connection point)
    // ------------------------------------------------------------------
    IConnectionPointContainer* cpc = nullptr;
    HRESULT qiHr = g_scale->QueryInterface(IID_IConnectionPointContainer, (void**)&cpc);
    std::cout << "[connectToScale] QueryInterface(IConnectionPointContainer) hr=0x"
        << std::hex << qiHr << std::dec << std::endl;

    if (qiHr == S_OK) {
        HRESULT fcpHr = cpc->FindConnectionPoint(__uuidof(OposScale_CCO::_IOPOSScaleEvents), &g_cp);
        std::cout << "[connectToScale] FindConnectionPoint(_IOPOSScaleEvents) hr=0x"
            << std::hex << fcpHr << std::dec << std::endl;

        if (fcpHr == S_OK) {
            g_sink = new ScaleSink(*g_scale, g_tcpServer);
            HRESULT adviseHr = g_cp->Advise(g_sink, &g_cookie);
            std::cout << "[connectToScale] Advise() hr=0x" << std::hex << adviseHr << std::dec
                << ", cookie=" << g_cookie << std::endl;

            try {
                bool capStatusUpdate = g_scale->CapStatusUpdate;
                std::cout << "[connectToScale] CapStatusUpdate=" << (capStatusUpdate ? "true" : "false") << std::endl;

                if (capStatusUpdate) {
                    g_scale->StatusNotify = SCAL_SN_ENABLED;
                    long resultCode = g_scale->ResultCode;
                    std::cout << "[connectToScale] StatusNotify set, ResultCode=" << resultCode << std::endl;

                    if (resultCode == OPOS_SUCCESS) {
                        g_scale->DeviceEnabled = true;
                        bool enabled = g_scale->DeviceEnabled;
                        std::cout << "[connectToScale] DeviceEnabled set -> readback=" << (enabled ? "true" : "false") << std::endl;

                        if (enabled) {
                            g_scale->DataEventEnabled = true;
                            std::cout << "[connectToScale] Live weighing enabled." << std::endl;
                            if (g_tcpServer)
                                g_tcpServer->broadcastStatus("Live weighing active on " + g_currentProfile);
                        }
                    }
                }
            }
            catch (_com_error& e) {
                std::cout << "[connectToScale] COM error enabling live weighing: "
                    << e.ErrorMessage() << " (hr=0x" << std::hex << e.Error() << std::dec << ")"
                    << " — scale is connected but live events may not be active." << std::endl;
            }
            catch (...) {
                std::cout << "[connectToScale] Unknown exception enabling live weighing "
                    << "— scale is connected but live events may not be active." << std::endl;
            }
        }
        else {
            std::cout << "[connectToScale] WARNING: no connection point found for scale events — "
                << "live weighing/status updates will NOT work." << std::endl;
        }
        cpc->Release();
    }
    else {
        std::cout << "[connectToScale] WARNING: scale object does not support IConnectionPointContainer — "
            << "live weighing/status updates will NOT work." << std::endl;
    }

    // Reply to the client that requested connect
    if (g_tcpServer && replyClient != INVALID_SOCKET)
        g_tcpServer->sendToClient(replyClient,
            "{\"type\":\"response\",\"status\":\"success\","
            "\"message\":\"Connected to scale\",\"profile\":\"" + g_currentProfile + "\"}");

    return true;
}

//bool connectToScale(const std::string& profile, SOCKET replyClient)
//{
//    // Already connected — just reply success, don't disconnect/reconnect
//    if (g_scale && g_scale->Claimed) {
//        std::cout << "Scale already connected: " << g_currentProfile << std::endl;
//        if (g_tcpServer && replyClient != INVALID_SOCKET)
//            g_tcpServer->sendToClient(replyClient,
//                "{\"type\":\"response\",\"status\":\"success\","
//                "\"message\":\"Connected to scale\",\"profile\":\"" + g_currentProfile + "\"}");
//        return true;
//    }
//
//    // Create OPOS.Scale COM object (must be on same thread as CoInitialize)
//    if (!g_scale) {
//        HRESULT hr = g_scale.CreateInstance("OPOS.Scale");
//        if (FAILED(hr)) {
//            std::cout << "CreateInstance OPOS.Scale failed: 0x"
//                << std::hex << hr << std::dec << std::endl;
//            if (g_tcpServer) {
//                std::string err = "Failed to create OPOS Scale object";
//                g_tcpServer->broadcastError(err);
//                if (replyClient != INVALID_SOCKET)
//                    g_tcpServer->sendToClient(replyClient,
//                        "{\"type\":\"response\",\"status\":\"error\","
//                        "\"message\":\"Failed to create OPOS COM object\"}");
//            }
//            return false;
//        }
//        std::cout << "OPOS.Scale COM object created OK" << std::endl;
//    }
//
//    // Build profile list to try
//    std::vector<std::string> profiles;
//    if (!profile.empty()) {
//        profiles.push_back(profile);
//    }
//    else {
//        profiles = { "TableScale" };
//    }
//
//    // Try each profile
//    bool claimed = false;
//    for (const auto& p : profiles) {
//        std::cout << "Trying profile: " << p << " ... " << std::flush;
//        try {
//            long rc = g_scale->Open(p.c_str());
//            if (rc != OPOS_SUCCESS) {
//                std::cout << "Open failed RC=" << rc << std::endl;
//                continue;
//            }
//            g_scale->ClaimDevice(1000);
//            if (g_scale->Claimed) {
//                claimed = true;
//                g_currentProfile = p;
//                std::cout << "SUCCESS!" << std::endl;
//                break;
//            }
//            else {
//                std::cout << "Claim failed" << std::endl;
//                g_scale->Close();
//            }
//        }
//        catch (_com_error& e) {
//            std::cout << "COM error: " << e.ErrorMessage() << std::endl;
//            try { g_scale->Close(); }
//            catch (...) {}
//        }
//    }
//
//    if (!claimed) {
//        std::cout << "Failed to connect to any scale." << std::endl;
//        if (g_tcpServer) {
//            g_tcpServer->broadcastError("Could not connect to any scale profile");
//            if (replyClient != INVALID_SOCKET)
//                g_tcpServer->sendToClient(replyClient,
//                    "{\"type\":\"response\",\"status\":\"error\","
//                    "\"message\":\"Failed to connect to scale\"}");
//        }
//        return false;
//    }
//
//    std::cout << "Connected to: " << g_currentProfile << std::endl;
//    if (g_tcpServer)
//        g_tcpServer->broadcastStatus("Connected to " + g_currentProfile);
//
//    // ------------------------------------------------------------------
//    // Setup event sink (connection point)
//    // ------------------------------------------------------------------
//    IConnectionPointContainer* cpc = nullptr;
//    if (g_scale->QueryInterface(IID_IConnectionPointContainer, (void**)&cpc) == S_OK) {
//        if (cpc->FindConnectionPoint(__uuidof(OposScale_CCO::_IOPOSScaleEvents), &g_cp) == S_OK) {
//
//            g_sink = new ScaleSink(*g_scale, g_tcpServer);
//            g_cp->Advise(g_sink, &g_cookie);
//
//            if (g_scale->CapStatusUpdate) {
//                g_scale->StatusNotify = SCAL_SN_ENABLED;
//                if (g_scale->ResultCode == OPOS_SUCCESS) {
//                    g_scale->DeviceEnabled = true;
//                    if (g_scale->DeviceEnabled) {
//                        g_scale->DataEventEnabled = true;
//                        std::cout << "Live weighing enabled." << std::endl;
//                        if (g_tcpServer)
//                            g_tcpServer->broadcastStatus("Live weighing active on " + g_currentProfile);
//                    }
//                }
//            }
//        }
//        cpc->Release();
//    }
//
//    // Reply to the client that requested connect
//    if (g_tcpServer && replyClient != INVALID_SOCKET)
//        g_tcpServer->sendToClient(replyClient,
//            "{\"type\":\"response\",\"status\":\"success\","
//            "\"message\":\"Connected to scale\",\"profile\":\"" + g_currentProfile + "\"}");
//
//    return true;
//}


// ---------------------------------------------------------------------------
// Enable live weighing (call from main thread)
// ---------------------------------------------------------------------------
void enableLive(SOCKET replyClient)
{
    if (!g_scale || !g_scale->Claimed) {
        if (g_tcpServer && replyClient != INVALID_SOCKET)
            g_tcpServer->sendToClient(replyClient,
                "{\"type\":\"response\",\"status\":\"error\","
                "\"message\":\"Scale not connected\"}");
        return;
    }

    if (!g_scale->CapStatusUpdate) {
        if (g_tcpServer && replyClient != INVALID_SOCKET)
            g_tcpServer->sendToClient(replyClient,
                "{\"type\":\"response\",\"status\":\"error\","
                "\"message\":\"Scale does not support live weighing\"}");
        return;
    }

    g_scale->StatusNotify = SCAL_SN_ENABLED;
    g_scale->DeviceEnabled = true;
    g_scale->DataEventEnabled = true;

    std::cout << "Live weighing re-enabled." << std::endl;

    if (g_tcpServer && replyClient != INVALID_SOCKET)
        g_tcpServer->sendToClient(replyClient,
            "{\"type\":\"response\",\"status\":\"success\","
            "\"message\":\"Live weighing enabled\"}");
}

// ---------------------------------------------------------------------------
// Read weight on demand (call from main thread)
// ---------------------------------------------------------------------------
void readWeight(SOCKET replyClient)
{
    if (!g_scale || !g_scale->DeviceEnabled) {
        if (g_tcpServer && replyClient != INVALID_SOCKET)
            g_tcpServer->sendToClient(replyClient,
                "{\"type\":\"response\",\"status\":\"error\","
                "\"message\":\"Scale not connected or not enabled\"}");
        return;
    }

    int rawWeight = g_scale->ScaleLiveWeight;
    int units = g_scale->WeightUnits;
    double kg = rawWeight * 0.001;

    std::string unitStr;
    switch (units) {
    case SCAL_WU_GRAM:     unitStr = "g";  break;
    case SCAL_WU_KILOGRAM: unitStr = "kg"; break;
    case SCAL_WU_OUNCE:    unitStr = "oz"; break;
    case SCAL_WU_POUND:    unitStr = "lb"; break;
    default:               unitStr = "g";
    }

    std::ostringstream oss;
    oss << "{\"type\":\"response\",\"status\":\"success\","
        << "\"weight\":" << kg
        << ",\"unit\":\"" << unitStr << "\""
        << ",\"raw\":" << rawWeight << "}";

    if (g_tcpServer && replyClient != INVALID_SOCKET)
        g_tcpServer->sendToClient(replyClient, oss.str());
}

// ---------------------------------------------------------------------------
// Command handler — runs on TCP handler thread
// Posts work to main thread via PostThreadMessage to keep COM on STA thread
// ---------------------------------------------------------------------------
void handleCommand(SOCKET client, const std::string& command, const std::string&)
{
    std::cout << "Command: " << command << std::endl;

    auto postToMain = [&](UINT msg, SOCKET c) {
        std::lock_guard<std::mutex> lk(g_pendingMutex);
        g_pendingClient = c;
        PostThreadMessage(g_mainThreadId, msg, 0, 0);
        };

    if (command.find("\"connect\"") != std::string::npos) {

        // Extract optional profile name
        std::string profile;
        size_t pos = command.find("\"name\"");
        if (pos != std::string::npos) {
            pos = command.find(":", pos);
            if (pos != std::string::npos) {
                pos = command.find("\"", pos);
                if (pos != std::string::npos) {
                    ++pos;
                    size_t end = command.find("\"", pos);
                    if (end != std::string::npos)
                        profile = command.substr(pos, end - pos);
                }
            }
        }

        {
            std::lock_guard<std::mutex> lk(g_pendingMutex);
            g_pendingProfile = profile;
            g_pendingClient = client;
        }
        PostThreadMessage(g_mainThreadId, WM_SCALE_CONNECT, 0, 0);

    }
    else if (command.find("\"disconnect\"") != std::string::npos) {

        postToMain(WM_SCALE_DISCONNECT, client);

    }
    else if (command.find("\"enable_live\"") != std::string::npos) {

        postToMain(WM_SCALE_LIVE_ON, client);

    }
    else if (command.find("\"read_weight\"") != std::string::npos) {

        postToMain(WM_SCALE_READ, client);

    }
    else if (command.find("\"status\"") != std::string::npos) {

        // Status is safe to answer directly (no COM needed)
        if (g_tcpServer) {
            if (g_currentProfile.empty()) {
                g_tcpServer->sendToClient(client,
                    "{\"type\":\"response\",\"status\":\"disconnected\","
                    "\"message\":\"Not connected to any scale\"}");
            }
            else {
                g_tcpServer->sendToClient(client,
                    "{\"type\":\"response\",\"status\":\"connected\","
                    "\"profile\":\"" + g_currentProfile + "\"}");
            }
        }

    }
    else {
        if (g_tcpServer)
            g_tcpServer->sendToClient(client,
                "{\"type\":\"response\",\"status\":\"error\","
                "\"message\":\"Unknown command\"}");
    }
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main()
{
    g_mainThreadId = GetCurrentThreadId();
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);

    std::cout << "==========================================" << std::endl;
    std::cout << "OPOS Scale TCP Server v3.0" << std::endl;
    std::cout << "==========================================" << std::endl;

    // Initialize COM on the main thread (STA — required for OPOS events)
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        std::cerr << "COM init failed: 0x" << std::hex << hr << std::endl;
        return 1;
    }
    std::cout << "COM initialized (STA) on main thread." << std::endl;

    // Start TCP server
    g_tcpServer = new SimpleTCPServer(8080);
    if (!g_tcpServer->start()) {
        std::cerr << "Failed to start TCP server on port 8080" << std::endl;
        delete g_tcpServer;
        CoUninitialize();
        return 1;
    }

    // Register command handler (runs on handler threads)
    g_tcpServer->setCommandHandler(handleCommand);

    connectToScale("TableScale", INVALID_SOCKET);
    connectScanner();
    std::cout << "TCP Server on port 8080 : ready." << std::endl;
    std::cout << "Commands: connect, disconnect, status, read_weight, enable_live" << std::endl;
    std::cout << "Press Ctrl+C to stop." << std::endl;
    std::cout << "==========================================" << std::endl;

    // ------------------------------------------------------------------
    // Main message loop — COM events and scale operations all run here
    // ------------------------------------------------------------------
    MSG msg;
    while (g_running) {
        // Use PeekMessage so we can check g_running
        if (!GetMessage(&msg, nullptr, 0, 0))
            break;

        // Handle custom scale messages before TranslateMessage/DispatchMessage
        if (msg.message == WM_SCALE_CONNECT) {
            std::string profile;
            SOCKET client = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lk(g_pendingMutex);
                profile = g_pendingProfile;
                client = g_pendingClient;
            }
            std::cout << "Main thread: connect to '" << (profile.empty() ? "auto" : profile) << "'" << std::endl;
            connectToScale(profile, client);
            continue;
        }

        if (msg.message == WM_SCALE_DISCONNECT) {
            SOCKET client = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lk(g_pendingMutex);
                client = g_pendingClient;
            }
            disconnectScale();
            if (g_tcpServer && client != INVALID_SOCKET)
                g_tcpServer->sendToClient(client,
                    "{\"type\":\"response\",\"status\":\"success\","
                    "\"message\":\"Disconnected from scale\"}");
            continue;
        }

        if (msg.message == WM_SCALE_LIVE_ON) {
            SOCKET client = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lk(g_pendingMutex);
                client = g_pendingClient;
            }
            enableLive(client);
            continue;
        }

        if (msg.message == WM_SCALE_READ) {
            SOCKET client = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lk(g_pendingMutex);
                client = g_pendingClient;
            }
            readWeight(client);
            continue;
        }

        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // ------------------------------------------------------------------
    // Cleanup
    // ------------------------------------------------------------------
    std::cout << "Cleaning up..." << std::endl;
    disconnectScale();
    disconnectScanner();
    if (g_scale)
        g_scale.Release();

    if (g_scanner) g_scanner.Release();

    if (g_tcpServer) {
        g_tcpServer->stop();
        delete g_tcpServer;
        g_tcpServer = nullptr;
    }

    CoUninitialize();
    std::cout << "Server stopped." << std::endl;
    return 0;
}


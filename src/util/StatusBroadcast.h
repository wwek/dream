/******************************************************************************\
 * Copyright (c) 2025
 *
 * Author(s):
 *  wwek
 *
 * Description:
 *  DRM status broadcast via Unix Domain Socket
 *  Provides real-time DRM receiver status information to external clients
 *
 ******************************************************************************
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation; either version 2 of the License, or (at your option) any later
 * version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program; if not, write to the Free Software Foundation, Inc.,
 * 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
\******************************************************************************/

#ifndef STATUSBROADCAST_H
#define STATUSBROADCAST_H

#include "../GlobalDefinitions.h"
#include "../Parameter.h"
#include <string>
#include <vector>
#include <thread>
#include <atomic>

// Forward declarations
class CDRMReceiver;

/**
 * @brief Unix Domain Socket server for broadcasting DRM status
 *
 * Broadcasts JSON-formatted DRM receiver status to connected clients
 * every 500ms. Supports multiple concurrent clients.
 */
class CStatusBroadcast
{
public:
    CStatusBroadcast();
    ~CStatusBroadcast();

    /**
     * @brief Start the status broadcast service
     * @param pReceiver Pointer to DRM receiver instance
     * @param strCustomPath Custom socket path (optional, defaults to /tmp/dream_status_{PID}.sock)
     * @return true if started successfully
     */
    bool Start(CDRMReceiver* pReceiver, const std::string& strCustomPath = "");

    /**
     * @brief Stop the status broadcast service
     */
    void Stop();

    /**
     * @brief Check if service is running
     */
    bool IsRunning() const { return bRunning; }

    /**
     * @brief Get the socket path
     */
    std::string GetSocketPath() const { return strSocketPath; }

private:
    /**
     * @brief Main broadcast loop (runs in separate thread)
     */
    void BroadcastLoop();

    /**
     * @brief Accept new client connections (non-blocking)
     */
    void AcceptNewClients();

    /**
     * @brief Broadcast JSON status to all connected clients
     * @param strJSON JSON string to broadcast
     */
    void BroadcastToClients(const std::string& strJSON);

    /**
     * @brief Enqueue and flush a JSON line to a single client
     * @return false if the client disconnected or overflowed its send buffer
     */
    bool SendToClient(size_t iClientIndex, const std::string& strJSON);

    /**
     * @brief Collect current DRM status as JSON string
     * @param bConsumePending Pop at most one pending MOT media object when true
     * @param pPoppedSerial Optional output for the popped media object's serial
     * @param pReplayBaseJSON Optional output for status JSON without media_content
     * @return JSON string containing status information
     */
    std::string CollectStatusJSON(bool bConsumePending = true,
                                  unsigned long long* pPoppedSerial = nullptr,
                                  std::string* pReplayBaseJSON = nullptr);

    /**
     * @brief Convert ETypeRxStatus to integer
     * Reference: KiwiSDR ConsoleIO.cpp:395-403
     */
    static int ETypeRxStatus2int(ETypeRxStatus eStatus);

    /**
     * @brief Convert bandwidth index to kHz value
     * @param iBandwidthIndex Bandwidth index (0-5)
     * @return Bandwidth in kHz (4.5, 5, 9, 10, 18, 20)
     */
    static _REAL GetBandwidthKHz(int iBandwidthIndex);

    /**
     * @brief Escape special characters for JSON string
     * @param str Input string
     * @return JSON-escaped string
     */
    static std::string EscapeJSON(const std::string& str);

    /**
     * @brief Encode binary data to Base64 string
     * @param data Pointer to binary data
     * @param len Length of data in bytes
     * @return Base64-encoded string
     */
    static std::string Base64Encode(const unsigned char* data, size_t len);

    /**
     * @brief Escape special characters for JSON string (implementation)
     * @param str Input string
     * @return JSON-escaped string
     */
    static std::string JsonEscape(const std::string& str);

    /**
     * @brief Create socket path with PID
     * Format: /tmp/dream_status_{PID}.sock
     */
    static std::string CreateSocketPath();

    // Member variables
    CDRMReceiver*           pDRMReceiver;
    std::string             strSocketPath;
    int                     iServerFd;

    /* Connected clients. strPending holds the unsent tail of a previous
       broadcast when a non-blocking send() could not write the whole line
       at once (partial write / EAGAIN). bNeedsCachedReplay is set for clients
       connecting after earlier pending media was already drained so they still
       receive the latest cached EPG / picture snapshot once. */
    struct CClient
    {
        int         fd;
        std::string strPending;
        bool        bNeedsCachedReplay;
    };
    std::vector<CClient>    vecClients;
    std::thread             broadcastThread;
    std::atomic<bool>       bRunning;
    bool                    bAnyMediaConsumed;

    // Update interval in milliseconds (same as KiwiSDR GUI_CONTROL_UPDATE_TIME)
    static const int        UPDATE_INTERVAL_MS = 500;
};

#endif // STATUSBROADCAST_H

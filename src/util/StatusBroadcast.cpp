/******************************************************************************\
 * Copyright (c) 2025
 *
 * Author(s):
 *  wwek
 *
 * Description:
 *  Implementation of DRM status broadcast via Unix Domain Socket
 *  Reference: KiwiSDR extensions/DRM/dream/linux/ConsoleIO.cpp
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

#include "StatusBroadcast.h"
#include "../DrmReceiver.h"
#include "../Parameter.h"
#include "../tables/TableFAC.h"
#include "../datadecoding/DataDecoder.h"

#ifndef _WIN32
// Unix-specific headers for Unix Domain Sockets
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

#include <cstring>
#include <algorithm>
#include <map>
#include <cstdio>
#include <ctime>
#include <sstream>
#include <iomanip>
#include <chrono>

CStatusBroadcast::CStatusBroadcast()
    : pDRMReceiver(nullptr)
    , strSocketPath("")
    , iServerFd(-1)
    , bRunning(false)
    , bAnyMediaConsumed(false)
{
}

CStatusBroadcast::~CStatusBroadcast()
{
    Stop();
}

bool CStatusBroadcast::Start(CDRMReceiver* pReceiver, const std::string& strCustomPath)
{
#ifdef _WIN32
    // Windows: Unix Domain Sockets not supported
    // TODO: Implement Windows Named Pipes or TCP socket alternative
    (void)pReceiver;
    (void)strCustomPath;
    fprintf(stderr, "StatusBroadcast: Not implemented on Windows\n");
    return false;
#else
    // Unix/Linux/macOS: Use Unix Domain Sockets
    if (bRunning)
        return false;

    if (pReceiver == nullptr)
        return false;

    pDRMReceiver = pReceiver;

    // Use custom path if provided, otherwise generate default path
    if (!strCustomPath.empty())
        strSocketPath = strCustomPath;
    else
        strSocketPath = CreateSocketPath();

    // Remove old socket file if exists (previous unclean exit)
    struct stat st;
    if (stat(strSocketPath.c_str(), &st) == 0)
    {
        fprintf(stderr, "StatusBroadcast: Removing stale socket file %s\n", strSocketPath.c_str());
        unlink(strSocketPath.c_str());
    }

    // Create Unix Domain Socket
    iServerFd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (iServerFd < 0)
    {
        fprintf(stderr, "StatusBroadcast: Failed to create socket: %s\n", strerror(errno));
        return false;
    }

    // Set non-blocking mode
    int flags = fcntl(iServerFd, F_GETFL, 0);
    fcntl(iServerFd, F_SETFL, flags | O_NONBLOCK);

    // Bind socket
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, strSocketPath.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(iServerFd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
    {
        fprintf(stderr, "StatusBroadcast: Failed to bind socket to %s: %s\n",
                strSocketPath.c_str(), strerror(errno));
        close(iServerFd);
        iServerFd = -1;
        return false;
    }

    // Listen for connections
    if (listen(iServerFd, 5) < 0)
    {
        fprintf(stderr, "StatusBroadcast: Failed to listen on socket: %s\n", strerror(errno));
        close(iServerFd);
        iServerFd = -1;
        unlink(strSocketPath.c_str());
        return false;
    }

    // Start broadcast thread
    bRunning = true;
    broadcastThread = std::thread(&CStatusBroadcast::BroadcastLoop, this);

    fprintf(stderr, "StatusBroadcast: Started on %s\n", strSocketPath.c_str());
    return true;
#endif
}

void CStatusBroadcast::Stop()
{
#ifdef _WIN32
    // Windows: Nothing to stop (not implemented)
    return;
#else
    // Unix/Linux/macOS
    if (!bRunning)
        return;

    bRunning = false;

    // Wait for thread to finish
    if (broadcastThread.joinable())
        broadcastThread.join();

    // Close all client connections
    for (const CClient& client : vecClients)
        close(client.fd);
    vecClients.clear();
    bAnyMediaConsumed = false;

    // Close server socket
    if (iServerFd >= 0)
    {
        close(iServerFd);
        iServerFd = -1;
    }

    // Remove socket file
    if (!strSocketPath.empty())
    {
        if (unlink(strSocketPath.c_str()) == 0)
        {
            fprintf(stderr, "StatusBroadcast: Removed socket file %s\n", strSocketPath.c_str());
        }
        else
        {
            fprintf(stderr, "StatusBroadcast: Failed to remove socket file %s: %s\n",
                    strSocketPath.c_str(), strerror(errno));
        }
    }

    fprintf(stderr, "StatusBroadcast: Stopped\n");
#endif
}

namespace {

struct CParamLockGuard
{
    CParameter& Parameters;
    explicit CParamLockGuard(CParameter& p) : Parameters(p) { Parameters.Lock(); }
    ~CParamLockGuard() { Parameters.Unlock(); }
    CParamLockGuard(const CParamLockGuard&) = delete;
    CParamLockGuard& operator=(const CParamLockGuard&) = delete;
};

struct SServiceSnapshot
{
    uint32_t iServiceID;
    std::string strLabel;
    bool bIsAudio;
    int iAudioCoding;
    _REAL rBitrateKbps;
    CAudioParam::EAudioMode eAudioMode;
    _REAL rPartABLenRat;
    bool bTextFlag;
    std::string strTextMessage;
    std::string strLanguageCode;
    int iLanguage;
    int iServiceDescr;
    std::string strCountryCode;
};

struct SStatusSnapshot
{
    int msc;
    int sdc;
    int fac;
    int timeSync;
    int frame;
    int inter;
    _REAL rIFLevel;
    _REAL rSNR;
    int iRobustness;
    int iBandwidth;
    bool bSignal;

    int iInterleaver;
    int iSDCMode;
    int iMSCMode;
    int iProtLevelA;
    int iProtLevelB;
    int iNumAudioServices;
    int iNumDataServices;
    _REAL rBandwidthKHz;

    int iYear;
    int iMonth;
    int iDay;
    int iUTCHour;
    int iUTCMin;
    bool bValidUTCOffsetAndSense;
    int iUTCOff;
    int iUTCSense;

    _REAL rWMERMSC;
    _REAL rMER;
    _REAL rSigmaEstimate;
    _REAL rMinDelay;
    _REAL rMaxDelay;

    _REAL rDCFrequency;
    _REAL rSampleOffset;
    _REAL rSampleRate;

    bool bHasJournalineService;
    std::vector<SServiceSnapshot> vecServices;
};

static std::string BuildMediaEntryJSON(const CMOTDABDec::CMediaSnapshot& Obj,
                                       const time_t tNow,
                                       std::string (*fnEscape)(const std::string&),
                                       std::string (*fnBase64)(const unsigned char*, size_t))
{
    std::ostringstream entry;
    if (Obj.eKind == CMOTDABDec::CMediaSnapshot::MK_EPG)
    {
        entry << "\"program_guide\":{";
        entry << "\"timestamp\":" << tNow;
        entry << ",\"name\":\"" << fnEscape(Obj.strName) << "\"";
        entry << ",\"description\":\"" << fnEscape(Obj.strContentDescription) << "\"";
        entry << ",\"size\":" << Obj.vecData.size();
        if (!Obj.vecData.empty())
            entry << ",\"data\":\"" << fnBase64(&Obj.vecData[0], Obj.vecData.size()) << "\"";
        entry << "}";
    }
    else
    {
        const char* pszKey = (Obj.eKind == CMOTDABDec::CMediaSnapshot::MK_SLIDESHOW)
            ? "slideshow" : "logo";
        entry << "\"" << pszKey << "\":{";
        entry << "\"timestamp\":" << tNow;
        entry << ",\"name\":\"" << fnEscape(Obj.strName) << "\"";
        entry << ",\"mime\":\"" << fnEscape(Obj.strMimeType) << "\"";
        entry << ",\"size\":" << Obj.vecData.size();
        if (!Obj.vecData.empty())
            entry << ",\"data\":\"" << fnBase64(&Obj.vecData[0], Obj.vecData.size()) << "\"";
        entry << "}";
    }
    return entry.str();
}

} // anonymous namespace

void CStatusBroadcast::BroadcastLoop()
{
#ifdef _WIN32
    // Windows: Not implemented
    return;
#else
    // Unix/Linux/macOS
    while (bRunning)
    {
        // Accept new client connections
        AcceptNewClients();

        // Do not pop or drain PendingMedia while zero clients are connected
        if (!vecClients.empty())
        {
            bool bAnyNeedsReplay = false;
            for (const CClient& client : vecClients)
            {
                if (client.bNeedsCachedReplay)
                {
                    bAnyNeedsReplay = true;
                    break;
                }
            }

            unsigned long long uiPoppedSerial = 0;
            std::string strReplayBase;
            std::string strJSON = CollectStatusJSON(true,
                                                    &uiPoppedSerial,
                                                    bAnyNeedsReplay ? &strReplayBase : nullptr);
            if (uiPoppedSerial != 0)
                bAnyMediaConsumed = true;

            BroadcastToClients(strJSON);

            /* Replay the latest cached EPG / picture snapshots once to any
               newly connected client if earlier pending items were already
               consumed before it joined (skipping any object just pushed). */
            if (bAnyNeedsReplay && !strReplayBase.empty() && pDRMReceiver != nullptr)
            {
                CDataDecoder* pDataDecoder = pDRMReceiver->GetDataDecoder();
                if (pDataDecoder != nullptr)
                {
                    CMOTDABDec::CMediaSnapshot Epg, Picture;
                    pDataDecoder->GetMediaSnapshots(Epg, Picture);
                    const time_t tNow = std::time(nullptr);

                    std::vector<std::string> vecReplayMsgs;
                    if (Epg.bValid && Epg.uiSerial != uiPoppedSerial)
                    {
                        vecReplayMsgs.push_back(
                            strReplayBase + ",\"media_content\":{" +
                            BuildMediaEntryJSON(Epg, tNow, &JsonEscape, &Base64Encode) + "}}");
                    }
                    if (Picture.bValid && Picture.uiSerial != uiPoppedSerial)
                    {
                        vecReplayMsgs.push_back(
                            strReplayBase + ",\"media_content\":{" +
                            BuildMediaEntryJSON(Picture, tNow, &JsonEscape, &Base64Encode) + "}}");
                    }

                    size_t idx = 0;
                    while (idx < vecClients.size())
                    {
                        if (!vecClients[idx].bNeedsCachedReplay)
                        {
                            ++idx;
                            continue;
                        }
                        vecClients[idx].bNeedsCachedReplay = false;
                        bool bAlive = true;
                        for (const std::string& strReplay : vecReplayMsgs)
                        {
                            if (!SendToClient(idx, strReplay))
                            {
                                bAlive = false;
                                break;
                            }
                        }
                        if (bAlive)
                            ++idx;
                    }
                }
            }
        }

        // Sleep for update interval
        std::this_thread::sleep_for(std::chrono::milliseconds(UPDATE_INTERVAL_MS));
    }
#endif
}

void CStatusBroadcast::AcceptNewClients()
{
#ifndef _WIN32
    // Unix/Linux/macOS only
    // Non-blocking accept loop for all pending connections
    for (;;)
    {
        int client_fd = accept(iServerFd, nullptr, nullptr);
        if (client_fd < 0)
            break;

        // Set non-blocking mode for client socket
        int flags = fcntl(client_fd, F_GETFL, 0);
        if (flags >= 0)
            fcntl(client_fd, F_SETFL, flags | O_NONBLOCK);

#ifdef SO_NOSIGPIPE
        int iNoSigPipe = 1;
        setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &iNoSigPipe, sizeof(iNoSigPipe));
#endif

        vecClients.push_back(CClient{client_fd, std::string(), bAnyMediaConsumed});
        fprintf(stderr, "StatusBroadcast: Client connected (fd=%d, total=%zu)\n",
                client_fd, vecClients.size());
    }
#endif
}

bool CStatusBroadcast::SendToClient(size_t iClientIndex, const std::string& strJSON)
{
#ifndef _WIN32
    if (iClientIndex >= vecClients.size())
        return false;

    const size_t MAX_PENDING_BYTES = 8u * 1024u * 1024u;
    CClient& client = vecClients[iClientIndex];
    client.strPending += strJSON;
    client.strPending += '\n';

    bool bFailed = false;
    while (!client.strPending.empty())
    {
        const ssize_t sent = send(client.fd, client.strPending.data(),
                                  client.strPending.size(), MSG_NOSIGNAL);
        if (sent > 0)
        {
            client.strPending.erase(0, static_cast<size_t>(sent));
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;  /* socket buffer full, retry on next tick */
        if (sent < 0 && errno == EINTR)
            continue;
        bFailed = true;
        break;
    }

    if (bFailed || client.strPending.size() > MAX_PENDING_BYTES)
    {
        /* Client disconnected or is not draining its socket */
        fprintf(stderr, "StatusBroadcast: Client disconnected (fd=%d)\n", client.fd);
        close(client.fd);
        vecClients.erase(vecClients.begin() + static_cast<std::ptrdiff_t>(iClientIndex));
        return false;
    }
    return true;
#else
    (void)iClientIndex;
    (void)strJSON;
    return false;
#endif
}

void CStatusBroadcast::BroadcastToClients(const std::string& strJSON)
{
#ifndef _WIN32
    // Unix/Linux/macOS only
    if (vecClients.empty())
        return;

    size_t idx = 0;
    while (idx < vecClients.size())
    {
        if (SendToClient(idx, strJSON))
            ++idx;
    }
#else
    (void)strJSON;
#endif
}

std::string CStatusBroadcast::CollectStatusJSON(bool bConsumePending,
                                                unsigned long long* pPoppedSerial,
                                                std::string* pReplayBaseJSON)
{
    if (pPoppedSerial != nullptr)
        *pPoppedSerial = 0;
    if (pReplayBaseJSON != nullptr)
        pReplayBaseJSON->clear();

    if (pDRMReceiver == nullptr)
        return "{}";

    CParameter& Parameters = *pDRMReceiver->GetParameters();
    CDataDecoder* pDataDecoder = pDRMReceiver->GetDataDecoder();

    /* =====================================================================
       Phase 1: Acquire Parameters.Lock() via RAII guard, copy ONLY scalars,
       short strings and service metadata, then immediately release it.
       Never call into CDataDecoder while holding Parameters.Lock()!
       ===================================================================== */
    SStatusSnapshot snap;
    snap.bSignal = false;
    snap.rSNR = 0.0;
    snap.iRobustness = -1;
    snap.iBandwidth = -1;
    snap.iInterleaver = -1;
    snap.iSDCMode = -1;
    snap.iMSCMode = -1;
    snap.iProtLevelA = -1;
    snap.iProtLevelB = -1;
    snap.iNumAudioServices = 0;
    snap.iNumDataServices = 0;
    snap.rBandwidthKHz = 0.0;
    snap.rWMERMSC = -1.0;
    snap.rMER = -1.0;
    snap.rSigmaEstimate = -1.0;
    snap.rMinDelay = -1.0;
    snap.rMaxDelay = -1.0;
    snap.bHasJournalineService = false;

    {
        CParamLockGuard paramGuard(Parameters);

        snap.bSignal = (Parameters.GetAcquiState() == AS_WITH_SIGNAL);

        snap.msc = ETypeRxStatus2int(Parameters.ReceiveStatus.SLAudio.GetStatus());
        snap.sdc = ETypeRxStatus2int(Parameters.ReceiveStatus.SDC.GetStatus());
        snap.fac = ETypeRxStatus2int(Parameters.ReceiveStatus.FAC.GetStatus());
        snap.timeSync = ETypeRxStatus2int(Parameters.ReceiveStatus.TSync.GetStatus());
        snap.frame = ETypeRxStatus2int(Parameters.ReceiveStatus.FSync.GetStatus());

        ETypeRxStatus soundCardStatusI = Parameters.ReceiveStatus.InterfaceI.GetStatus();
        ETypeRxStatus soundCardStatusO = Parameters.ReceiveStatus.InterfaceO.GetStatus();
        snap.inter = ETypeRxStatus2int(soundCardStatusO == NOT_PRESENT ||
            (soundCardStatusI != NOT_PRESENT && soundCardStatusI != RX_OK)
                ? soundCardStatusI : soundCardStatusO);

        snap.rIFLevel = Parameters.GetIFSignalLevel();

        snap.iYear = Parameters.iYear;
        snap.iMonth = Parameters.iMonth;
        snap.iDay = Parameters.iDay;
        snap.iUTCHour = Parameters.iUTCHour;
        snap.iUTCMin = Parameters.iUTCMin;
        snap.bValidUTCOffsetAndSense = Parameters.bValidUTCOffsetAndSense;
        snap.iUTCOff = Parameters.iUTCOff;
        snap.iUTCSense = Parameters.iUTCSense;

        snap.rDCFrequency = Parameters.GetDCFrequency();
        snap.rSampleOffset = Parameters.rResampleOffset;
        snap.rSampleRate = Parameters.GetSigSampleRate();

        if (snap.bSignal)
        {
            snap.rSNR = Parameters.GetSNR();
            snap.iRobustness = (int)Parameters.GetWaveMode();
            snap.iBandwidth = (int)Parameters.GetSpectrumOccup();
            snap.iInterleaver = (int)Parameters.eSymbolInterlMode;
            snap.iSDCMode = (int)Parameters.eSDCCodingScheme;
            snap.iMSCMode = (int)Parameters.eMSCCodingScheme;
            snap.iProtLevelA = Parameters.MSCPrLe.iPartA;
            snap.iProtLevelB = Parameters.MSCPrLe.iPartB;
            snap.iNumAudioServices = Parameters.iNumAudioService;
            snap.iNumDataServices = Parameters.iNumDataService;
            snap.rBandwidthKHz = GetBandwidthKHz(snap.iBandwidth);

            snap.rWMERMSC = Parameters.rWMERMSC;
            snap.rMER = Parameters.rMER;
            snap.rSigmaEstimate = Parameters.rSigmaEstimate;
            snap.rMinDelay = Parameters.rMinDelay;
            snap.rMaxDelay = Parameters.rMaxDelay;

            const int iMaxServices = std::min(static_cast<int>(Parameters.Service.size()), MAX_NUM_SERVICES);
            snap.vecServices.reserve(static_cast<size_t>(iMaxServices));
            for (int i = 0; i < iMaxServices; i++)
            {
                const CService& service = Parameters.Service[i];
                if (!service.IsActive())
                    continue;

                SServiceSnapshot s;
                s.iServiceID = service.iServiceID;
                s.strLabel = service.strLabel;
                s.bIsAudio = (service.eAudDataFlag == CService::SF_AUDIO);
                s.iAudioCoding = (int)service.AudioParam.eAudioCoding;
                s.rBitrateKbps = Parameters.GetBitRateKbps(i, !s.bIsAudio);
                s.eAudioMode = service.AudioParam.eAudioMode;
                s.rPartABLenRat = s.bIsAudio ? Parameters.PartABLenRatio(i) : (_REAL) 0.0;
                s.bTextFlag = service.AudioParam.bTextflag;
                s.strTextMessage = service.AudioParam.strTextMessage;
                s.strLanguageCode = service.strLanguageCode;
                s.iLanguage = service.iLanguage;
                s.iServiceDescr = service.iServiceDescr;
                s.strCountryCode = service.strCountryCode;
                snap.vecServices.push_back(std::move(s));

                if (!s.bIsAudio &&
                    service.DataParam.ePacketModInd == CDataParam::PM_PACKET_MODE &&
                    service.DataParam.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
                    service.DataParam.iUserAppIdent == DAB_AT_JOURNALINE)
                {
                    snap.bHasJournalineService = true;
                }
            }
        }
    }

    /* =====================================================================
       Phase 2: With Parameters unlocked, query CDataDecoder once under its
       leaf MediaStateMutex to fetch media flags + at most 1 pending object.
       ===================================================================== */
    CDataDecoder::CMediaBroadcastState mediaState;
    if (snap.bSignal && pDataDecoder != nullptr)
        pDataDecoder->CollectMediaBroadcastState(mediaState, bConsumePending);

    if (pPoppedSerial != nullptr && mediaState.bHasPendingMedia)
        *pPoppedSerial = mediaState.PendingObject.uiSerial;

    /* =====================================================================
       Phase 3: Completely lock-free Base64 encoding and JSON assembly.
       ===================================================================== */
    const time_t tNow = std::time(nullptr);
    std::ostringstream json;
    json << std::fixed << std::setprecision(1);
    json << "{";
    json << "\"timestamp\":" << tNow << ",";

    // DRM time information (from DRM transmission)
    json << "\"drm_time\":{";

    if (snap.iYear == 0 && snap.iMonth == 0 && snap.iDay == 0 &&
        snap.iUTCHour == 0 && snap.iUTCMin == 0)
    {
        json << "\"valid\":false";
    }
    else
    {
        json << "\"valid\":true,";
        json << "\"year\":" << snap.iYear << ",";
        json << "\"month\":" << snap.iMonth << ",";
        json << "\"day\":" << snap.iDay << ",";
        json << "\"hour\":" << snap.iUTCHour << ",";
        json << "\"min\":" << snap.iUTCMin << ",";

        struct tm timeinfo = {};
        timeinfo.tm_year = snap.iYear - 1900;
        timeinfo.tm_mon = snap.iMonth - 1;
        timeinfo.tm_mday = snap.iDay;
        timeinfo.tm_hour = snap.iUTCHour;
        timeinfo.tm_min = snap.iUTCMin;
        timeinfo.tm_sec = 0;

#ifdef _WIN32
        time_t drm_timestamp = _mkgmtime(&timeinfo);
#else
        time_t drm_timestamp = timegm(&timeinfo);
#endif

        if (drm_timestamp != -1)
            json << "\"timestamp\":" << drm_timestamp << ",";
        else
            json << "\"timestamp\":0,";

        json << "\"has_local_offset\":" << (snap.bValidUTCOffsetAndSense ? "true" : "false");

        if (snap.bValidUTCOffsetAndSense)
        {
            int offset_minutes = snap.iUTCOff * 30;
            if (snap.iUTCSense == 1)
                offset_minutes = -offset_minutes;
            json << ",\"offset_min\":" << offset_minutes;
        }
    }

    json << "},";

    // Status indicators
    json << "\"status\":{";
    json << "\"io\":" << snap.inter << ",";
    json << "\"time\":" << snap.timeSync << ",";
    json << "\"frame\":" << snap.frame << ",";
    json << "\"fac\":" << snap.fac << ",";
    json << "\"sdc\":" << snap.sdc << ",";
    json << "\"msc\":" << snap.msc;
    json << "},";

    // Signal quality
    json << "\"signal\":{";
    json << "\"if_level_db\":" << snap.rIFLevel << ",";
    json << "\"snr_db\":" << snap.rSNR;

    if (snap.bSignal)
    {
        if (snap.rWMERMSC >= 0.0)
            json << ",\"wmer_db\":" << snap.rWMERMSC;

        if (snap.rMER >= 0.0)
            json << ",\"mer_db\":" << snap.rMER;

        if (snap.rSigmaEstimate >= 0.0)
        {
            json << ",\"doppler_hz\":" << std::setprecision(2) << snap.rSigmaEstimate;
            json << std::setprecision(1);
        }

        if (snap.rMinDelay >= 0.0)
        {
            json << ",\"delay_min_ms\":" << std::setprecision(2) << snap.rMinDelay;
            if (snap.rMaxDelay >= 0.0)
                json << ",\"delay_max_ms\":" << std::setprecision(2) << snap.rMaxDelay;
            json << std::setprecision(1);
        }
    }

    json << "},";

    // Frequency parameters
    json << "\"frequency\":{";
    json << "\"dc_offset_hz\":" << std::setprecision(2) << snap.rDCFrequency;

    int iSampleOffsetPPM = (snap.rSampleRate > 0)
        ? (int)(snap.rSampleOffset / snap.rSampleRate * 1e6) : 0;

    json << ",\"sample_offset_hz\":" << std::setprecision(2) << snap.rSampleOffset;
    json << ",\"sample_offset_ppm\":" << iSampleOffsetPPM;
    json << std::setprecision(1);
    json << "}";

    if (snap.bSignal)
    {
        json << ",\"mode\":{";
        json << "\"robustness\":" << snap.iRobustness << ",";
        json << "\"bandwidth\":" << snap.iBandwidth << ",";
        json << "\"bandwidth_khz\":" << std::setprecision(1) << snap.rBandwidthKHz << ",";
        json << "\"interleaver\":" << snap.iInterleaver;
        json << "},";

        json << "\"coding\":{";
        json << "\"sdc_qam\":" << snap.iSDCMode << ",";
        json << "\"msc_qam\":" << snap.iMSCMode << ",";
        json << "\"protection_a\":" << snap.iProtLevelA << ",";
        json << "\"protection_b\":" << snap.iProtLevelB;
        json << "},";

        json << "\"services\":{";
        json << "\"audio\":" << snap.iNumAudioServices << ",";
        json << "\"data\":" << snap.iNumDataServices;
        json << "}";

        json << ",\"service_list\":[";
        for (size_t i = 0; i < snap.vecServices.size(); i++)
        {
            const SServiceSnapshot& service = snap.vecServices[i];
            if (i > 0)
                json << ",";

            json << "{";
            json << "\"id\":\"" << std::hex << std::uppercase << service.iServiceID << std::dec << "\",";
            json << "\"label\":\"" << EscapeJSON(service.strLabel) << "\",";
            json << "\"is_audio\":" << (service.bIsAudio ? "true" : "false") << ",";

            if (service.bIsAudio)
            {
                json << "\"audio_coding\":" << service.iAudioCoding << ",";
                json << std::setprecision(2);
                json << "\"bitrate_kbps\":" << service.rBitrateKbps;
                json << std::setprecision(1);

                json << ",\"audio_mode\":";
                switch (service.eAudioMode)
                {
                case CAudioParam::AM_MONO:
                    json << "\"Mono\"";
                    break;
                case CAudioParam::AM_STEREO:
                    json << "\"Stereo\"";
                    break;
                case CAudioParam::AM_P_STEREO:
                    json << "\"P-Stereo\"";
                    break;
                default:
                    json << "\"Unknown\"";
                    break;
                }

                if (service.rPartABLenRat != (_REAL) 0.0)
                {
                    json << ",\"protection_mode\":\"UEP\"";
                    json << ",\"protection_percent\":" << std::setprecision(1) << (service.rPartABLenRat * 100.0);
                }
                else
                {
                    json << ",\"protection_mode\":\"EEP\"";
                }

                if (service.bTextFlag && !service.strTextMessage.empty())
                {
                    json << ",\"text\":\"" << EscapeJSON(service.strTextMessage) << "\"";
                }

                if (!service.strLanguageCode.empty() && service.strLanguageCode != "---")
                {
                    json << ",\"language\":{";
                    json << "\"code\":\"" << EscapeJSON(service.strLanguageCode) << "\",";
                    json << "\"name\":\"" << EscapeJSON(GetISOLanguageName(service.strLanguageCode)) << "\"";
                    json << "}";
                }
                else if (service.iLanguage > 0 && service.iLanguage < LEN_TABLE_LANGUAGE_CODE)
                {
                    json << ",\"language\":{";
                    json << "\"fac_id\":" << service.iLanguage << ",";
                    json << "\"name\":\"" << EscapeJSON(strTableLanguageCode[service.iLanguage]) << "\"";
                    json << "}";
                }

                if (service.iServiceDescr > 0 && service.iServiceDescr < LEN_TABLE_PROG_TYPE_CODE)
                {
                    json << ",\"program_type\":{";
                    json << "\"id\":" << service.iServiceDescr << ",";
                    json << "\"name\":\"" << EscapeJSON(strTableProgTypCod[service.iServiceDescr]) << "\"";
                    json << "}";
                }
            }
            else
            {
                json << std::setprecision(2);
                json << "\"bitrate_kbps\":" << service.rBitrateKbps;
                json << std::setprecision(1);
            }

            if (!service.strCountryCode.empty() && service.strCountryCode != "--")
            {
                json << ",\"country\":{";
                json << "\"code\":\"" << EscapeJSON(service.strCountryCode) << "\",";
                json << "\"name\":\"" << EscapeJSON(GetISOCountryName(service.strCountryCode)) << "\"";
                json << "}";
            }

            json << "}";
        }
        json << "]";
    }

    // Media availability flags
    const bool bHasProgramGuide = snap.bSignal && (mediaState.bHasEpgApp || mediaState.bHasEpgSnapshot);
    const bool bHasJournaline = snap.bSignal && (snap.bHasJournalineService || mediaState.bHasJournalineApp);
    const bool bHasSlideshow = snap.bSignal && mediaState.bHasSlideshowApp;

    json << ",\"media\":{";
    json << "\"program_guide\":" << (bHasProgramGuide ? "true" : "false");
    json << ",\"journaline\":" << (bHasJournaline ? "true" : "false");
    json << ",\"slideshow\":" << (bHasSlideshow ? "true" : "false");
    json << "}";

    if (pReplayBaseJSON != nullptr && snap.bSignal)
        *pReplayBaseJSON = json.str();

    // Append media_content section only if a new object was popped (ONE-TIME PUSH)
    if (snap.bSignal && mediaState.bHasPendingMedia)
    {
        json << ",\"media_content\":{"
             << BuildMediaEntryJSON(mediaState.PendingObject, tNow, &JsonEscape, &Base64Encode)
             << "}";
    }

    json << "}";

    return json.str();
}

std::string CStatusBroadcast::Base64Encode(const unsigned char* data, size_t len)
{
    // Validate input pointer to prevent null pointer dereference
    if (data == nullptr || len == 0)
    {
        return "";
    }

    static const char base64_chars[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string ret;
    ret.reserve(((len + 2) / 3) * 4);
    int i = 0;
    int j = 0;
    unsigned char char_array_3[3];
    unsigned char char_array_4[4];

    while (len--) {
        char_array_3[i++] = *(data++);
        if (i == 3) {
            char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
            char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
            char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);
            char_array_4[3] = char_array_3[2] & 0x3f;

            for(i = 0; (i <4) ; i++)
                ret += base64_chars[char_array_4[i]];
            i = 0;
        }
    }

    if (i)
    {
        for(j = i; j < 3; j++)
            char_array_3[j] = '\0';

        char_array_4[0] = ( char_array_3[0] & 0xfc) >> 2;
        char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
        char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);

        for (j = 0; (j < i + 1); j++)
            ret += base64_chars[char_array_4[j]];

        while((i++ < 3))
            ret += '=';
    }

    return ret;
}

std::string CStatusBroadcast::JsonEscape(const std::string& str)
{
    std::ostringstream o;
    const size_t n = str.size();
    size_t i = 0;
    while (i < n)
    {
        const unsigned char c = static_cast<unsigned char>(str[i]);

        if (c < 0x80)
        {
            switch (c)
            {
            case '"':  o << "\\\""; break;
            case '\\': o << "\\\\"; break;
            case '\b': o << "\\b";  break;
            case '\f': o << "\\f";  break;
            case '\n': o << "\\n";  break;
            case '\r': o << "\\r";  break;
            case '\t': o << "\\t";  break;
            default:
                if (c < 0x20)
                    o << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                      << static_cast<unsigned int>(c) << std::dec;
                else
                    o << static_cast<char>(c);
                break;
            }
            i++;
            continue;
        }

        /* Validate the UTF-8 multi-byte sequence. Invalid bytes (e.g. EBU
           Latin-1 characters in DRM text messages) are emitted as \u00XX so
           the resulting JSON is always valid UTF-8. */
        size_t len = 0;
        if ((c & 0xE0) == 0xC0)      len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;

        bool bValid = (len != 0 && i + len <= n);
        unsigned int cp = 0;
        if (bValid)
        {
            cp = (len == 2) ? (c & 0x1F) : (len == 3) ? (c & 0x0F) : (c & 0x07);
            for (size_t k = 1; k < len; k++)
            {
                const unsigned char cc = static_cast<unsigned char>(str[i + k]);
                if ((cc & 0xC0) != 0x80)
                {
                    bValid = false;
                    break;
                }
                cp = (cp << 6) | (cc & 0x3F);
            }
        }
        if (bValid)
        {
            if ((len == 2 && cp < 0x80) ||
                (len == 3 && cp < 0x800) ||
                (len == 3 && cp >= 0xD800 && cp <= 0xDFFF) ||
                (len == 4 && cp < 0x10000) ||
                (len == 4 && cp > 0x10FFFF))
                bValid = false;
        }

        if (bValid)
        {
            o.write(str.data() + i, static_cast<std::streamsize>(len));
            i += len;
        }
        else
        {
            o << "\\u" << std::hex << std::setw(4) << std::setfill('0')
              << static_cast<unsigned int>(c) << std::dec;
            i++;
        }
    }
    return o.str();
}

int CStatusBroadcast::ETypeRxStatus2int(ETypeRxStatus eStatus)
{
    // Reference: KiwiSDR ConsoleIO.cpp:395-403
    switch (eStatus)
    {
    case RX_OK:      return 0;
    case CRC_ERROR:  return 1;
    case DATA_ERROR: return 2;
    case NOT_PRESENT: return -1;
    default:         return -1;
    }
}

_REAL CStatusBroadcast::GetBandwidthKHz(int iBandwidthIndex)
{
    // Convert bandwidth index to kHz value
    // Reference: DRM standard bandwidth values
    switch (iBandwidthIndex)
    {
    case 0: return 4.5;   // SO_0: 4.5 kHz
    case 1: return 5.0;   // SO_1: 5 kHz
    case 2: return 9.0;   // SO_2: 9 kHz
    case 3: return 10.0;  // SO_3: 10 kHz
    case 4: return 18.0;  // SO_4: 18 kHz
    case 5: return 20.0;  // SO_5: 20 kHz
    default: return 0.0;
    }
}

std::string CStatusBroadcast::EscapeJSON(const std::string& str)
{
    /* Single shared implementation (see JsonEscape) */
    return JsonEscape(str);
}

std::string CStatusBroadcast::CreateSocketPath()
{
    return std::string("/tmp/dream_status.sock");
}

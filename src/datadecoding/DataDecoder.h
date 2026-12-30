/******************************************************************************\
 * Technische Universitaet Darmstadt, Institut fuer Nachrichtentechnik
 * Copyright (c) 2001
 *
 * Author(s):
 *	Volker Fischer
 *
 * Description:
 *	See DataDecoder.cpp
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

#if !defined(DATADECODER_H__3B0BA660_CA3452363E7A0D31912__INCLUDED_)
#define DATADECODER_H__3B0BA660_CA3452363E7A0D31912__INCLUDED_

#include "../GlobalDefinitions.h"
#include "../Parameter.h"
#include "../util/Modul.h"
#include "../util/CRC.h"
#include "../util/Vector.h"
#include "DABMOT.h"
#include "MOTSlideShow.h"

class CExperiment;
class CJournaline;
class CNews;

/* Definitions ****************************************************************/
/* Maximum number of packets per stream */
#define MAX_NUM_PACK_PER_STREAM					4

/* Define for application types */
#define DAB_AT_DREAM_EXPERIMENTAL 1
#define DAB_AT_MOTSLIDESHOW 2
#define DAB_AT_BROADCASTWEBSITE 3
#define DAB_AT_TPEG 4
#define DAB_AT_DGPS 5
#define DAB_AT_TMC 	6
#define DAB_AT_EPG 	7
#define DAB_AT_JAVA 	8
#define DAB_AT_DMB 	9
#define DAB_AT_IPDC 	0xa
#define DAB_AT_VOICE 	0xb
#define DAB_AT_MIDDLEWARE 	0xc
#define DAB_AT_JOURNALINE 0x44A

class CDataDecoder:public CReceiverModul < _BINARY, _BINARY >
{
  public:
    CDataDecoder ();
    virtual ~CDataDecoder ();

    enum EAppType
    { AT_NOT_SUP, AT_MOTSLIDESHOW, AT_JOURNALINE,
	AT_BROADCASTWEBSITE, AT_TPEG, AT_DGPS, AT_TMC, AT_EPG,
	    AT_JAVA, AT_EXPERIMENTAL, AT_DMB, AT_VOICE, AT_MIDDLEWARE, AT_IPDC
    };

    bool GetMOTObject (CMOTObject & NewPic, const EAppType eAppTypeReq);
    bool GetMOTDirectory (CMOTDirectory & MOTDirectoryOut, const EAppType eAppTypeReq);
	CMOTDABDec *getApplication(int iPacketID) { return (iPacketID>=0 && iPacketID<MAX_NUM_PACK_PER_STREAM)?&MOTObject[iPacketID]:nullptr; }
    /* Thread-safe copy of the latest EPG / image MOT objects collected from
       all packet IDs (see CMOTDABDec::CMediaSnapshot). */
    bool GetMediaSnapshots (CMOTDABDec::CMediaSnapshot & Epg,
                            CMOTDABDec::CMediaSnapshot & Picture);
    /* Pop the oldest completed MOT media object not yet sent to the status
       broadcast (ordered by creation across packet IDs). */
    bool PopPendingMedia (CMOTDABDec::CMediaSnapshot & Snapshot);
    void GetNews (const int iObjID, CNews & News);
    EAppType GetAppType ()
    {
		return eAppType[iServPacketID];
    }
    EAppType GetAppType(int iPacketID)
    {
        if (iPacketID >= 0 && iPacketID < MAX_NUM_PACK_PER_STREAM)
            return eAppType[iPacketID];
        return AT_NOT_SUP;
    }
    /* True only when the SDC type 5 application set contains a real MOT
       Slideshow application (DAB AppID 2 / DRM AppID 4, ETSI TS 101 968).
       MOT picture objects on their own (station logos carried in an EPG /
       Broadcast Website carousel) do NOT constitute a slideshow service. */
    bool IsSlideshowApplication() const { return bSlideshowApp; }
    /* True as soon as the SDC type 5 application set contains an EPG
       data application (DAB AppID 7, or the 0x5E0 / 1504 MOT Broadcast
       Website / EPG logo carousel used by CNR-1 6030 kHz). Signalling
       only: no complete MOT object is required, so the Guide indicator
       can light right after synchronisation. */
    bool HasEpgApplication() const { return bEpgApp; }
    /* True when a packet-mode application of the given type is registered for
       any packet ID. SDC type 5 applications attached to an audio service are
       not represented in Parameters.Service[], so they are invisible to a
       service-table based check (e.g. CNR-1 Journaline on 6030 kHz). */
    bool HasApplication(EAppType eType) const
    {
        for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
            if (eAppType[i] == eType)
                return true;
        return false;
    }

  protected:
    class CDataUnit
    {
      public:
	CVector < _BINARY > vecbiData;
	bool bOK;
	bool bReady;

	void Reset ()
	{
	    vecbiData.Init (0);
	    bOK = false;
	    bReady = false;
	}
    };

    int iTotalPacketSize;
    int iNumDataPackets;
    int iMaxPacketDataSize;
    int iServPacketID;
    CVector < int >veciCRCOk;

    bool DoNotProcessData;

    int iContInd[MAX_NUM_PACK_PER_STREAM];
    CDataUnit DataUnit[MAX_NUM_PACK_PER_STREAM];
    CMOTDABDec MOTObject[MAX_NUM_PACK_PER_STREAM];
    CJournaline& Journaline;
    CExperiment& Experiment;
    uint32_t iOldJournalineServiceID;

    EAppType eAppType[MAX_NUM_PACK_PER_STREAM];
    bool bSlideshowApp;
    bool bEpgApp;

    /* Signature of the SDC application configuration that the packet / MOT
       state machine was initialised for. Repeated SDC blocks with the same
       configuration must not reset long MOT data units. */
    bool bInitConfigValid;
    bool bLastInitOK;
    std::string strInitConfig;

    virtual void InitInternal (CParameter & Parameters);
    virtual void ProcessDataInternal (CParameter & Parameters);

    int iEPGService;
    int iEPGPacketID;
    void DecodeEPG(const CParameter& Parameters);
	EAppType GetAppType(const CDataParam&);

};


#endif // !defined(DATADECODER_H__3B0BA660_CA3452363E7A0D31912__INCLUDED_)

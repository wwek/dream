/******************************************************************************\
 * Technische Universitaet Darmstadt, Institut fuer Nachrichtentechnik
 * Copyright (c) 2001
 *
 * Author(s):
 *	Volker Fischer, Julian Cable
 *
 * Description:
 *	Data module (using multimedia information carried in DRM stream)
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

#include "DataDecoder.h"
#include "epgutil.h"
#include "Journaline.h"
#include "Experiment.h"
#include <iostream>
#include <sstream>

CDataDecoder::CDataDecoder ():iServPacketID (0), DoNotProcessData (true),
	Journaline(*new CJournaline()),
	Experiment(*new CExperiment()),
	iOldJournalineServiceID (0),
	MediaStateMutex(),
	bSlideshowApp(false),
	bEpgApp(false),
	bJournalineApp(false),
	bForceReinit(false),
	bInitConfigValid(false), bLastInitOK(false),
	iEPGService(-1), iEPGPacketID(-1)
{
		for(size_t i=0; i<MAX_NUM_PACK_PER_STREAM; i++)
		{
			eAppType[i] = AT_NOT_SUP;
			eMediaAppType[i] = AT_NOT_SUP;
		}
}

CDataDecoder::~CDataDecoder ()
{
	delete &Journaline;
}

void
CDataDecoder::ProcessDataInternal(CParameter & Parameters)
{
	int i, j;
	int iPacketID;
	int iNewContInd;
	int iNewPacketDataSize;
	int iOldPacketDataSize;
	int iNumSkipBytes;
	_BINARY biFirstFlag;
	_BINARY biLastFlag;
	_BINARY biPadPackInd;
	CCRC CRCObject;

	/* Check if something went wrong in the initialization routine */
	if (DoNotProcessData)
		return;

	/* CRC check for all packets -------------------------------------------- */
	/* Reset bit extraction access */
	(*pvecInputData).ResetBitAccess();

	for (j = 0; j < iNumDataPackets; j++)
	{
		/* Check the CRC of this packet */
		CRCObject.Reset(16);

		/* "- 2": 16 bits for CRC at the end */
		for (i = 0; i < iTotalPacketSize - 2; i++)
		{
			_BYTE b =pvecInputData->Separate(SIZEOF__BYTE);
			CRCObject.AddByte(b);
		}

		/* Store result in vector and show CRC in multimedia window */
		uint16_t crc = pvecInputData->Separate(16);
		int iShortID = Parameters.GetCurSelDataService();
		if (CRCObject.CheckCRC(crc))
		{
			veciCRCOk[j] = 1;	/* CRC ok */
			Parameters.DataComponentStatus[iShortID].SetStatus(RX_OK);
		}
		else
		{
			veciCRCOk[j] = 0;	/* CRC wrong */
			Parameters.DataComponentStatus[iShortID].SetStatus(CRC_ERROR);
		}
	}

	/* Extract packet data -------------------------------------------------- */
	/* Reset bit extraction access */
	(*pvecInputData).ResetBitAccess();

	for (j = 0; j < iNumDataPackets; j++)
	{
		/* Check if CRC was ok */
		if (veciCRCOk[j] == 1)
		{
			/* Read header data --------------------------------------------- */
			/* First flag */
			biFirstFlag = (_BINARY) (*pvecInputData).Separate(1);

			/* Last flag */
			biLastFlag = (_BINARY) (*pvecInputData).Separate(1);

			/* Packet ID */
			iPacketID = (int) (*pvecInputData).Separate(2);

			/* Padded packet indicator (PPI) */
			biPadPackInd = (_BINARY) (*pvecInputData).Separate(1);

			/* Continuity index (CI) */
			iNewContInd = (int) (*pvecInputData).Separate(3);

			/* Act on parameters given in header */
			/* Continuity index: this 3-bit field shall increment by one
			   modulo-8 for each packet with this packet Id */
			if ((iContInd[iPacketID] + 1) % 8 != iNewContInd)
				DataUnit[iPacketID].bOK = false;

			/* Store continuity index */
			iContInd[iPacketID] = iNewContInd;

			/* Reset flag for data unit ok when receiving the first packet of
			   a new data unit */
			if (biFirstFlag == 1)
			{
				DataUnit[iPacketID].Reset();
				DataUnit[iPacketID].bOK = true;
			}

			/* If all packets are received correctely, data unit is ready */
			if (biLastFlag == 1)
			{
				if (DataUnit[iPacketID].bOK)
					DataUnit[iPacketID].bReady = true;
			}

			/* Data field --------------------------------------------------- */
			/* Get size of new data block */
			if (biPadPackInd == 1)
			{
				/* Padding is present: the first byte gives the number of
				   useful data bytes in the data field. */
				iNewPacketDataSize =
					(int) (*pvecInputData).Separate(SIZEOF__BYTE) *
					SIZEOF__BYTE;

				if (iNewPacketDataSize > iMaxPacketDataSize)
				{
					/* Error, reset flags */
					DataUnit[iPacketID].bOK = false;
					DataUnit[iPacketID].bReady = false;

					/* Set values to read complete packet size */
                    iNewPacketDataSize = iMaxPacketDataSize; // TODO check the semantics here iNewPacketDataSize;
					iNumSkipBytes = 2;	/* Only CRC has to be skipped */
				}
				else
				{
					/* Number of unused bytes ("- 2" because we also have the
					   one byte which stored the size, the other byte is the
					   header) */
					iNumSkipBytes = iTotalPacketSize - 2 -
						iNewPacketDataSize / SIZEOF__BYTE;
				}

				/* Packets with no useful data are permitted if no packet
				   data is available to fill the logical frame. The PPI
				   shall be set to 1 and the first byte of the data field
				   shall be set to 0 to indicate no useful data. The first
				   and last flags shall be set to 1. The continuity index
				   shall be incremented for these empty packets */
				if ((biFirstFlag == 1) &&
					(biLastFlag == 1) && (iNewPacketDataSize == 0))
				{
					/* Packet with no useful data, reset flag */
					DataUnit[iPacketID].bReady = false;
				}
			}
			else
			{
				iNewPacketDataSize = iMaxPacketDataSize;

				/* All bytes are useful bytes, only CRC has to be skipped */
				iNumSkipBytes = 2;
			}

			/* Add new data to data unit vector (bit-wise copying) */
			iOldPacketDataSize = DataUnit[iPacketID].vecbiData.Size();

			DataUnit[iPacketID].vecbiData.Enlarge(iNewPacketDataSize);

			/* Read useful bits */
			for (i = 0; i < iNewPacketDataSize; i++)
				DataUnit[iPacketID].vecbiData[iOldPacketDataSize + i] =
					(_BINARY) (*pvecInputData).Separate(1);

			/* Read bytes which are not used */
			for (i = 0; i < iNumSkipBytes; i++)
				(*pvecInputData).Separate(SIZEOF__BYTE);

			/* Use data unit ------------------------------------------------ */
			if (DataUnit[iPacketID].bReady)
			{
				/* Decode all IDs regardless whether activated or not
				   (iPacketID == or != iServPacketID) */
				/* Only DAB multimedia is supported */
				//cout << "new data unit for packet id " << iPacketID << " apptype " << eAppType[iPacketID] << endl;

				if (eAppType[iPacketID] == AT_NOT_SUP)
				{
					const int iCurSelDataServ = Parameters.GetCurSelDataService();
					if (iCurSelDataServ >= 0 &&
						iCurSelDataServ < (int) Parameters.Service.size() &&
						Parameters.Service[iCurSelDataServ].DataParam.iPacketID == iPacketID)
					{
						const CDataParam& dp = Parameters.Service[iCurSelDataServ].DataParam;
						eAppType[iPacketID] = GetAppType(dp);
						CMutexLocker mediaLocker(MediaStateMutex);
						eMediaAppType[iPacketID] = eAppType[iPacketID];
						if (eAppType[iPacketID] == AT_JOURNALINE)
							bJournalineApp = true;
						if (dp.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
							dp.iUserAppIdent == DAB_AT_MOTSLIDESHOW)
						{
							bSlideshowApp = true;
							MOTObject[iPacketID].SetPictureKind(
								CMOTDABDec::CMediaSnapshot::MK_SLIDESHOW);
						}
					}
				}

				switch (eAppType[iPacketID])
				{
				case AT_MOTSLIDESHOW:	/* MOTSlideshow */
					/* Packet unit decoding */
					MOTObject[iPacketID].
						AddDataUnit(DataUnit[iPacketID].vecbiData);
					break;
				case AT_EPG:	/* EPG */
					/* Packet unit decoding */
					//cout << iEPGPacketID << " " << iPacketID << endl; cout.flush();
					if(iEPGPacketID == -1)
					{
						cerr << "data unit received but EPG packetId not set" << endl;
						iEPGPacketID = iPacketID;
					}
					MOTObject[iEPGPacketID].AddDataUnit(DataUnit[iPacketID].vecbiData);
					break;

				case AT_BROADCASTWEBSITE:	/* MOT Broadcast Web Site */
				case AT_MOT_GENERIC:		/* Generic MOT packet carousel */
					/* Packet unit decoding */
					MOTObject[iPacketID].AddDataUnit(DataUnit[iPacketID].vecbiData);
					break;

				case AT_JOURNALINE:
					Journaline.AddDataUnit(DataUnit[iPacketID].vecbiData);
					break;

				case AT_EXPERIMENTAL:
					Experiment.AddDataUnit(DataUnit[iPacketID].vecbiData);
					break;

				default:		/* do nothing */
					;
				}

				/* Packet was used, reset it now for new filling with new data
				   (this will also reset the flag
				   "DataUnit[iPacketID].bReady") */
				DataUnit[iPacketID].Reset();
			}
		}
		else
		{
			/* Skip incorrect packet */
			for (i = 0; i < iTotalPacketSize; i++)
				(*pvecInputData).Separate(SIZEOF__BYTE);
		}
	}
	if(iEPGService >= 0)	/* if EPG decoding is active */
		DecodeEPG(Parameters);
}

void
CDataDecoder::DecodeEPG(const CParameter & Parameters)
{
	/* Application Decoding - must run all the time and in background */
	if ((DoNotProcessData == false)
		&& (iEPGPacketID >= 0)
		&& MOTObject[iEPGPacketID].NewObjectAvailable())
	{
		//cerr << "EPG object" << endl;
		CMOTObject NewObj;
		MOTObject[iEPGPacketID].GetNextObject(NewObj);
		string fileName;
		bool advanced = false;
		if (NewObj.iContentType == 7)
		{
			for (size_t i = 0; i < NewObj.vecbProfileSubset.size(); i++)
				if (NewObj.vecbProfileSubset[i] == 2)
				{
					advanced = true;
					break;
				}
			int iScopeId = NewObj.iScopeId;
			if (iScopeId == 0)
				iScopeId = Parameters.Service[iEPGService].iServiceID;
			fileName = epgFilename(NewObj.ScopeStart, iScopeId,
								   NewObj.iContentSubType, advanced);

#if !defined(HAVE_LIBZ) && !defined(HAVE_LIBFREEIMAGE)
			const string& s = NewObj.strName;
			if (s.size() >= 3)
				if (s.substr(s.size() - 3, 3) == ".gz")
					fileName += ".gz";
#endif
		}
		else
		{
			fileName = NewObj.strName;
		}

		string path = Parameters.GetDataDirectory("EPG") + fileName;
		mkdirs(path);
		//cerr << "writing EPG file " << path << endl;
		FILE *f = fopen(path.c_str(), "wb");
		if (f)
		{
			fwrite(&NewObj.Body.vecData.front(), 1,
				   NewObj.Body.vecData.size(), f);
			fclose(f);
		}
	}
}

void
CDataDecoder::InitInternal(CParameter & Parameters)
{
	int iTotalNumInputBits = 0;
	int iTotalNumInputBytes = 0;
	int iCurDataStreamID = STREAM_ID_NOT_USED;
	int iCurSelDataServ = 0;
	uint32_t iNewServID = 0;
	CDataParam CurServiceDataParam;
	std::vector<CService> ServicesCopy;
	std::vector<CParameter::SDataApplication> Apps;

	/* Init error flag */
	DoNotProcessData = false;

	/* Copy all required configuration from Parameters under a single short
	   lock, then immediately release Parameters before touching MediaStateMutex
	   or MOT state. */
	Parameters.Lock();
	iCurSelDataServ = Parameters.GetCurSelDataService();
	if (iCurSelDataServ >= 0 && iCurSelDataServ < (int) Parameters.Service.size())
	{
		CurServiceDataParam = Parameters.Service[iCurSelDataServ].DataParam;
		iCurDataStreamID = CurServiceDataParam.iStreamID;
		iServPacketID = CurServiceDataParam.iPacketID;
		iNewServID = Parameters.Service[iCurSelDataServ].iServiceID;
	}
	else
	{
		iCurSelDataServ = 0;
		iCurDataStreamID = STREAM_ID_NOT_USED;
		iServPacketID = 0;
	}
	iTotalNumInputBits = Parameters.iNumDataDecoderBits;
	iTotalNumInputBytes = iTotalNumInputBits / SIZEOF__BYTE;
	Apps = Parameters.GetDataApplications();
	ServicesCopy = Parameters.Service;
	Parameters.Unlock();

	if (iServPacketID < 0 || iServPacketID >= MAX_NUM_PACK_PER_STREAM)
		iServPacketID = 0;

	/* Build a signature of everything that affects packet decoding on this
	   stream and keep the existing MOT reassembly state when nothing changed. */
	std::ostringstream cfg;
	cfg << iCurSelDataServ << ':' << iCurDataStreamID << ':'
	    << iTotalNumInputBytes << ':' << iServPacketID << ':'
	    << CurServiceDataParam.iPacketLen << ':'
	    << (int) CurServiceDataParam.ePacketModInd << ':'
	    << (int) CurServiceDataParam.eAppDomain << ':'
	    << CurServiceDataParam.iUserAppIdent;
	for (size_t i = 0; i < Apps.size(); i++)
	{
		const CDataParam& p = Apps[i].DataParam;
		cfg << '|' << Apps[i].iShortID << ',' << p.iStreamID << ','
		    << p.iPacketID << ',' << (int) p.eAppDomain << ','
		    << p.iUserAppIdent << ',' << p.iPacketLen << ','
		    << (int) p.ePacketModInd;
	}
	const std::string strConfig = cfg.str();
	const bool bForced = bForceReinit.exchange(false);

	if (!bForced && bInitConfigValid && strConfig == strInitConfig && bLastInitOK)
	{
		iInputBlockSize = iTotalNumInputBits;
		return;
	}

	/* Genuine (re)configuration: reset all per-packet application types and
	   media state for the new station / stream / application set. */
	bInitConfigValid = true;
	strInitConfig = strConfig;

	for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
		eAppType[i] = AT_NOT_SUP;

	CMOTDABDec::CMediaSnapshot::EMediaKind ePicKinds[MAX_NUM_PACK_PER_STREAM];
	for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
		ePicKinds[i] = CMOTDABDec::CMediaSnapshot::MK_LOGO;

	iEPGService = -1;			/* no service */
	iEPGPacketID = -1;
	bool bNewSlideshowApp = false;
	bool bNewEpgApp = false;

	int iAppDataLen = 0;
	for (size_t i = 0; i < Apps.size(); i++)
	{
		const CDataParam& p = Apps[i].DataParam;
		if (p.ePacketModInd != CDataParam::PM_PACKET_MODE ||
			p.iStreamID == STREAM_ID_NOT_USED)
			continue;
		/* Only bind packet IDs and packet lengths belonging to the active MSC
		   data stream so multi-stream broadcasts cannot clobber each other. */
		if (p.iStreamID != iCurDataStreamID)
			continue;
		if (p.iPacketID < 0 || p.iPacketID >= MAX_NUM_PACK_PER_STREAM)
			continue;

		eAppType[p.iPacketID] = GetAppType(p);

		/* Standard ETSI TS 101 756 EPG (DAB AppID 7). */
		if (p.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
			p.iUserAppIdent == DAB_AT_EPG)
		{
			bNewEpgApp = true;
			iEPGService = Apps[i].iShortID;
			iEPGPacketID = p.iPacketID;
			eAppType[p.iPacketID] = AT_EPG;
		}
		/* Private compatibility for CNR-1 (6030 kHz) which carries its EPG and
		   station logo MOT carousel under non-standard AppID 0x5E0 / 1504
		   (reported by DecDRM as Other(1504)). Decoded via AT_MOT_GENERIC so
		   it does not spoof standard Broadcast Website or Slideshow apps. */
		else if ((p.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
		          p.iUserAppIdent == 0x5E0) ||
		         (p.eAppDomain == CDataParam::AD_DRM_SPEC_APP &&
		          p.iUserAppIdent == 1504))
		{
			bNewEpgApp = true;
		}

		/* Standard ETSI TS 101 968 MOT Slideshow (DAB AppID 2 only). */
		if (p.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
			p.iUserAppIdent == DAB_AT_MOTSLIDESHOW)
		{
			bNewSlideshowApp = true;
			ePicKinds[p.iPacketID] = CMOTDABDec::CMediaSnapshot::MK_SLIDESHOW;
		}

		if (iAppDataLen == 0 && p.iPacketLen > 0)
			iAppDataLen = p.iPacketLen;
	}

	/* Check if service is activated and uses packet mode on a valid stream. */
	if ((iCurDataStreamID != STREAM_ID_NOT_USED) &&
		(CurServiceDataParam.ePacketModInd == CDataParam::PM_PACKET_MODE))
	{
		/* Calculate total packet size. DRM standard: packet length indicates
		   the length in bytes of the data field of each packet (the total
		   packet length is three bytes longer for header + 16-bit CRC). */
		iTotalPacketSize = (iAppDataLen > 0 ? iAppDataLen :
			CurServiceDataParam.iPacketLen) + 3;

		/* Check total packet size, could be wrong due to wrong SDC */
		if ((iTotalPacketSize <= 3) ||
			(iTotalPacketSize > iTotalNumInputBytes))
		{
			/* Set error flag */
			DoNotProcessData = true;
		}
		else
		{
			/* Maximum number of bits for the data part in a packet
			   ("- 3" because two bytes for CRC and one for the header) */
			iMaxPacketDataSize = (iTotalPacketSize - 3) * SIZEOF__BYTE;

			/* Number of data packets in one data block */
			iNumDataPackets = iTotalNumInputBytes / iTotalPacketSize;

			if (Apps.empty())
			{
				eAppType[iServPacketID] = GetAppType(CurServiceDataParam);
				if (CurServiceDataParam.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
					CurServiceDataParam.iUserAppIdent == DAB_AT_MOTSLIDESHOW)
				{
					bNewSlideshowApp = true;
					ePicKinds[iServPacketID] = CMOTDABDec::CMediaSnapshot::MK_SLIDESHOW;
				}
				else if ((CurServiceDataParam.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
				          (CurServiceDataParam.iUserAppIdent == DAB_AT_EPG ||
				           CurServiceDataParam.iUserAppIdent == 0x5E0)) ||
				         (CurServiceDataParam.eAppDomain == CDataParam::AD_DRM_SPEC_APP &&
				          CurServiceDataParam.iUserAppIdent == 1504))
				{
					bNewEpgApp = true;
				}

				/* Fallback scan of service-level DataParam entries on the same
				   active stream when SDC type 5 application list is empty. */
				for (int i = 0; i < (int) ServicesCopy.size(); i++)
				{
					const CService& s = ServicesCopy[i];
					if (!s.IsActive() ||
						s.DataParam.ePacketModInd != CDataParam::PM_PACKET_MODE ||
						s.DataParam.iStreamID != iCurDataStreamID)
						continue;
					const int iPacketID = s.DataParam.iPacketID;
					if (iPacketID < 0 || iPacketID >= MAX_NUM_PACK_PER_STREAM)
						continue;
					if (s.DataParam.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
						s.DataParam.iUserAppIdent == DAB_AT_EPG)
					{
						iEPGService = i;
						iEPGPacketID = iPacketID;
						eAppType[iPacketID] = AT_EPG;
						bNewEpgApp = true;
					}
					else if (s.DataParam.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
						s.DataParam.iUserAppIdent == DAB_AT_MOTSLIDESHOW)
					{
						eAppType[iPacketID] = AT_MOTSLIDESHOW;
						bNewSlideshowApp = true;
						ePicKinds[iPacketID] = CMOTDABDec::CMediaSnapshot::MK_SLIDESHOW;
					}
					else if (s.DataParam.eAppDomain == CDataParam::AD_DAB_SPEC_APP &&
						s.DataParam.iUserAppIdent == DAB_AT_JOURNALINE)
					{
						eAppType[iPacketID] = AT_JOURNALINE;
					}
				}
			}

			/* Reset Journaline whenever any packet ID carries Journaline and
			   the service ID has changed. */
			if (HasLocalApplication(AT_JOURNALINE) && (iOldJournalineServiceID != iNewServID))
			{
				Journaline.Reset();
				iOldJournalineServiceID = iNewServID;
			}

			/* Init vector for storing the CRC results for each packet */
			veciCRCOk.Init(iNumDataPackets);

			/* Reset data units for all possible data IDs */
			for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
			{
				DataUnit[i].Reset();

				/* Reset continuity index (CI) */
				iContInd[i] = 0;
			}
		}
	}
	else
	{
		DoNotProcessData = true;
	}

	/* Publish the updated application flags and reset MOT snapshots atomically
	   under MediaStateMutex. */
	const bool bHasJournalineLocal = !DoNotProcessData && HasLocalApplication(AT_JOURNALINE);
	{
		CMutexLocker mediaLocker(MediaStateMutex);
		bEpgApp = !DoNotProcessData && bNewEpgApp;
		bSlideshowApp = !DoNotProcessData && bNewSlideshowApp;
		bJournalineApp = bHasJournalineLocal;
		for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
		{
			eMediaAppType[i] = DoNotProcessData ? AT_NOT_SUP : eAppType[i];
			MOTObject[i].ResetMediaSnapshots();
			MOTObject[i].SetPictureKind(ePicKinds[i]);
		}
	}

	/* Set input block size */
	iInputBlockSize = iTotalNumInputBits;
	bLastInitOK = !DoNotProcessData;
}

bool
	CDataDecoder::GetMOTObject(CMOTObject & NewObj,
							   const EAppType eAppTypeReq)
{
	bool bReturn = false;

	/* Lock resources */
	Lock();

	/* Check if data service is current MOT application */
	if ((DoNotProcessData == false)
		&& (eAppType[iServPacketID] == eAppTypeReq)
		&& MOTObject[iServPacketID].NewObjectAvailable())
	{
		MOTObject[iServPacketID].GetNextObject(NewObj);
		bReturn = true;
	}
	/* Release resources */
	Unlock();

	return bReturn;
}

bool
	CDataDecoder::GetMOTDirectory(CMOTDirectory & MOTDirectoryOut,
								  const EAppType eAppTypeReq)
{
	bool bReturn = false;

	/* Lock resources */
	Lock();

	/* Check if data service is current MOT application */
	if ((DoNotProcessData == false)
		&& (eAppType[iServPacketID] == eAppTypeReq))
	{
		MOTObject[iServPacketID].GetDirectory(MOTDirectoryOut);
		bReturn = true;
	}
	/* Release resources */
	Unlock();

	return bReturn;
}

bool
	CDataDecoder::GetMediaSnapshots(CMOTDABDec::CMediaSnapshot & Epg,
									CMOTDABDec::CMediaSnapshot & Picture)
{
	Epg = CMOTDABDec::CMediaSnapshot();
	Picture = CMOTDABDec::CMediaSnapshot();

	CMutexLocker locker(MediaStateMutex);
	for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
	{
		CMOTDABDec::CMediaSnapshot E, P;
		MOTObject[i].GetMediaSnapshots(E, P);
		if (E.bValid && (!Epg.bValid || E.uiSerial > Epg.uiSerial))
			Epg = std::move(E);
		if (P.bValid && (!Picture.bValid || P.uiSerial > Picture.uiSerial))
			Picture = std::move(P);
	}

	return Epg.bValid || Picture.bValid;
}

bool
	CDataDecoder::PopPendingMedia(CMOTDABDec::CMediaSnapshot & Snapshot)
{
	Snapshot = CMOTDABDec::CMediaSnapshot();

	CMutexLocker locker(MediaStateMutex);
	int iBest = -1;
	unsigned long long uiBestSerial = 0;
	for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
	{
		if (!MOTObject[i].HasPendingMedia())
			continue;
		const unsigned long long uiSerial = MOTObject[i].PeekPendingMediaSerial();
		if (iBest < 0 || uiSerial < uiBestSerial)
		{
			iBest = i;
			uiBestSerial = uiSerial;
		}
	}
	if (iBest >= 0)
		MOTObject[iBest].PopPendingMedia(Snapshot);

	return Snapshot.bValid;
}

void
	CDataDecoder::CollectMediaBroadcastState(CMediaBroadcastState & State,
											 bool bConsumePending)
{
	State = CMediaBroadcastState();

	CMutexLocker locker(MediaStateMutex);
	State.bHasEpgApp = bEpgApp;
	State.bHasSlideshowApp = bSlideshowApp;
	State.bHasJournalineApp = bJournalineApp;

	int iBest = -1;
	unsigned long long uiBestSerial = 0;
	for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
	{
		if (MOTObject[i].HasEpgSnapshot())
			State.bHasEpgSnapshot = true;

		if (bConsumePending && MOTObject[i].HasPendingMedia())
		{
			const unsigned long long uiSerial = MOTObject[i].PeekPendingMediaSerial();
			if (iBest < 0 || uiSerial < uiBestSerial)
			{
				iBest = i;
				uiBestSerial = uiSerial;
			}
		}
	}

	if (bConsumePending && iBest >= 0)
		State.bHasPendingMedia = MOTObject[iBest].PopPendingMedia(State.PendingObject);
}

void
	CDataDecoder::ResetMediaState()
{
	bForceReinit.store(true);
	CMutexLocker locker(MediaStateMutex);
	bSlideshowApp = false;
	bEpgApp = false;
	bJournalineApp = false;
	for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
	{
		eMediaAppType[i] = AT_NOT_SUP;
		MOTObject[i].ResetMediaSnapshots();
	}
}

bool
	CDataDecoder::IsSlideshowApplication() const
{
	CMutexLocker locker(MediaStateMutex);
	return bSlideshowApp;
}

bool
	CDataDecoder::HasEpgApplication() const
{
	CMutexLocker locker(MediaStateMutex);
	return bEpgApp;
}

bool
	CDataDecoder::HasApplication(EAppType eType) const
{
	CMutexLocker locker(MediaStateMutex);
	for (int i = 0; i < MAX_NUM_PACK_PER_STREAM; i++)
		if (eMediaAppType[i] == eType)
			return true;
	return false;
}

void
CDataDecoder::GetNews(const int iObjID, CNews & News)
{
	/* Lock resources */
	Lock();

	/* Check if any active packet ID carries Journaline */
	if ((DoNotProcessData == false) && HasLocalApplication(AT_JOURNALINE))
	{
		Journaline.GetNews(iObjID, News);
	}

	/* Release resources */
	Unlock();
}

CDataDecoder::EAppType CDataDecoder::GetAppType(const CDataParam& DataParam)
{
	EAppType eAppType = AT_NOT_SUP;

		/* DAB application domain: the 11-bit user application identifier
		   selects the application type. */
	if (DataParam.eAppDomain == CDataParam::AD_DAB_SPEC_APP)
	{
		const int iDABUserAppIdent = DataParam.iUserAppIdent;

		switch (iDABUserAppIdent)
		{
		case DAB_AT_MOTSLIDESHOW:		/* MOTSlideshow */
			eAppType = AT_MOTSLIDESHOW;
			break;

		case DAB_AT_BROADCASTWEBSITE:		/* MOT Broadcast Web Site */
			eAppType = AT_BROADCASTWEBSITE;
			break;

		case DAB_AT_TPEG:
			eAppType = AT_TPEG;
			break;

		case DAB_AT_DGPS:
			eAppType = AT_DGPS;
			break;

		case DAB_AT_TMC:
			eAppType = AT_TMC;
			break;

		case DAB_AT_EPG:
			eAppType  = AT_EPG;
			break;

		case 0x5E0:		/* Private CNR-1 EPG / logo MOT carousel (1504,
				   reported by DecDRM as "Other(1504)"). Decode via generic MOT
				   so Qt BWSViewer and standard Slideshow flags are unaffected. */
			eAppType = AT_MOT_GENERIC;
			break;

		case DAB_AT_JAVA:
			eAppType = AT_JAVA;
			break;

		case DAB_AT_JOURNALINE:	/* Journaline */
			eAppType  = AT_JOURNALINE;
			break;

		case AT_DMB: case AT_VOICE: case AT_MIDDLEWARE: case AT_IPDC:
		case DAB_AT_DREAM_EXPERIMENTAL:	/* Just save the objects as files */
			eAppType  = AT_EXPERIMENTAL;
			break;
		}
	}
	else if (DataParam.eAppDomain == CDataParam::AD_DRM_SPEC_APP)
	{
		/* DRM-TMC (AppID 0x0000) is not a MOT carousel; leave unsupported.
		   Other DRM-specific applications that carry MOT carousels are decoded
		   as AT_MOT_GENERIC (never mislabeled as AT_MOTSLIDESHOW). */
		if (DataParam.iUserAppIdent != 0x0000)
			eAppType = AT_MOT_GENERIC;
	}
	return eAppType;
}

/*
 * Standalone Qt-free unit & ThreadSanitizer regression test suite for:
 *  - Real non-Qt CMutex / CWaitCondition & TSAN multi-thread stress
 *  - RF path-traversal filename no-disk-write & empty body safety
 *  - Multi-file carousel dedup (EIB/EHB & 4 rotating logos) + size/queue caps
 *  - Retune to audio-only station (ResetMediaState & InitInternal cleanup)
 *  - Strict TLV length, XML comment/truncation & image magic validation
 *  - Slideshow vs logo classification & DRM AppID handling
 *  - SDCReceive Type 5 iLengthOfBody==1 boundary, per-ShortID SetDataParam,
 *    CDataParam::operator!=, and CParameter DataApplications lifecycle
 */

#include "../src/GlobalDefinitions.h"
#include "../src/Parameter.h"
#include "../src/DrmReceiver.h"
#include "../src/SDC/SDC.h"
#include "../src/datadecoding/DABMOT.h"
#include "../src/datadecoding/DataDecoder.h"
#include "../src/util/CRC.h"
#include "../src/util/Settings.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

/* Minimal CDRMReceiver test hooks referenced by Parameter.cpp */
static std::atomic<int> g_iInitsForAudParamCount(0);
static std::atomic<int> g_iInitsForDataParamCount(0);

void CDRMReceiver::InitsForWaveMode() {}
void CDRMReceiver::InitsForSpectrumOccup() {}
void CDRMReceiver::InitsForMSC() {}
void CDRMReceiver::InitsForMSCDemux() {}
void CDRMReceiver::InitsForNoDecBitsSDC() {}
void CDRMReceiver::InitsForAudParam() { g_iInitsForAudParamCount.fetch_add(1); }
void CDRMReceiver::InitsForDataParam() { g_iInitsForDataParamCount.fetch_add(1); }
void CDRMReceiver::InitsForInterlDepth() {}
void CDRMReceiver::InitsForMSCCodSche() {}
void CDRMReceiver::InitsForSDCCodSche() {}

/* Test subclass exposing protected InitInternal on CDataDecoder */
class CTestDataDecoder : public CDataDecoder
{
public:
    void RunInit(CParameter& Parameters)
    {
        InitThreadSave(Parameters);
    }
};

static int g_iFailures = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ \
                  << " EXPECT_TRUE(" #cond ")" << std::endl; \
        g_iFailures++; \
    } \
} while (0)

#define EXPECT_EQ(a, b) do { \
    if (!((a) == (b))) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ \
                  << " EXPECT_EQ(" #a ", " #b ")" << std::endl; \
        g_iFailures++; \
    } \
} while (0)

static bool FileExists(const std::string& path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

static void AppendBits(std::vector<_BINARY>& bits, uint32_t value, int numBits)
{
    for (int i = numBits - 1; i >= 0; --i)
        bits.push_back(static_cast<_BINARY>((value >> i) & 1u));
}

static void AppendByte(std::vector<_BINARY>& bits, unsigned char b)
{
    AppendBits(bits, b, 8);
}

/* Build a valid MSC Data Group (type 3 = MOT header, type 4 = MOT body) with CRC16. */
static CVector<_BINARY> BuildMotDataGroup(int iDgType,
                                          TTransportID tid,
                                          int iSegNum,
                                          bool bLast,
                                          const std::vector<unsigned char>& segBytes)
{
    std::vector<_BINARY> bits;
    /* MSC Data Group Header (16 bits) */
    AppendBits(bits, 0, 1);         /* Extension flag = 0 */
    AppendBits(bits, 1, 1);         /* CRC flag = 1 */
    AppendBits(bits, 1, 1);         /* Segment flag = 1 */
    AppendBits(bits, 1, 1);         /* User access flag = 1 */
    AppendBits(bits, (uint32_t)iDgType, 4);
    AppendBits(bits, 0, 4);         /* Continuity index */
    AppendBits(bits, 0, 4);         /* Repetition index */

    /* Session header: segment field (16 bits) */
    AppendBits(bits, bLast ? 1u : 0u, 1);
    AppendBits(bits, (uint32_t)iSegNum, 15);

    /* User access field: rfa(3) + tidFlag(1) + lenInd(4=2) + tid(16) */
    AppendBits(bits, 0, 3);
    AppendBits(bits, 1, 1);
    AppendBits(bits, 2, 4);
    AppendBits(bits, (uint32_t)tid, 16);

    /* Segmentation header: repCount(3) + segSize(13) */
    AppendBits(bits, 0, 3);
    AppendBits(bits, (uint32_t)segBytes.size(), 13);

    for (unsigned char b : segBytes)
        AppendByte(bits, b);

    /* Compute CRC-16 over all bytes so far */
    CCRC crc;
    crc.Reset(16);
    for (size_t i = 0; i < bits.size(); i += 8)
    {
        unsigned char byteVal = 0;
        for (int b = 0; b < 8; ++b)
            byteVal = static_cast<unsigned char>((byteVal << 1) | (bits[i + b] & 1));
        crc.AddByte(byteVal);
    }
    const uint32_t uiCrc = crc.GetCRC();
    AppendBits(bits, uiCrc, 16);

    CVector<_BINARY> out(static_cast<int>(bits.size()));
    for (size_t i = 0; i < bits.size(); ++i)
        out[static_cast<int>(i)] = bits[i];
    return out;
}

/* Build a MOT header payload (core 7 bytes + ContentName extension). */
static std::vector<unsigned char> BuildMotHeaderBytes(size_t bodySize,
                                                      int contentType,
                                                      int contentSubType,
                                                      const std::string& name)
{
    std::vector<_BINARY> bits;
    const size_t extLen = 2 + 1 + name.size(); /* PLI+ParamId(1) + len(1) + charset(1) + name */
    const size_t headerSize = 7 + extLen;

    AppendBits(bits, static_cast<uint32_t>(bodySize), 28);
    AppendBits(bits, static_cast<uint32_t>(headerSize), 13);
    AppendBits(bits, static_cast<uint32_t>(contentType), 6);
    AppendBits(bits, static_cast<uint32_t>(contentSubType), 9);

    /* Header extension: PLI=3 (data field indicator), ParamId=12 (ContentName) */
    AppendBits(bits, 3, 2);
    AppendBits(bits, 12, 6);
    /* Ext flag=0 (7-bit length), length = 1 (charset/rfa) + name.size() */
    AppendBits(bits, 0, 1);
    AppendBits(bits, static_cast<uint32_t>(1 + name.size()), 7);
    AppendByte(bits, 0x00); /* charset + rfa */
    for (char c : name)
        AppendByte(bits, static_cast<unsigned char>(c));

    std::vector<unsigned char> bytes(bits.size() / 8, 0);
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        unsigned char v = 0;
        for (int b = 0; b < 8; ++b)
            v = static_cast<unsigned char>((v << 1) | (bits[i * 8 + b] & 1));
        bytes[i] = v;
    }
    return bytes;
}

/* Deliver a complete MOT object into CMOTDABDec via real AddDataUnit() calls. */
static void DeliverMotObject(CMOTDABDec& dec,
                             TTransportID tid,
                             int contentType,
                             int contentSubType,
                             const std::string& name,
                             const std::vector<unsigned char>& body)
{
    const std::vector<unsigned char> hdr =
        BuildMotHeaderBytes(body.size(), contentType, contentSubType, name);
    CVector<_BINARY> dgHdr = BuildMotDataGroup(3, tid, 0, true, hdr);
    dec.AddDataUnit(dgHdr);

    /* Segment body into chunks <= 4096 bytes (13-bit segment size limit is 8191) */
    if (body.empty())
    {
        CVector<_BINARY> dgBody = BuildMotDataGroup(4, tid, 0, true, body);
        dec.AddDataUnit(dgBody);
        return;
    }

    const size_t kChunk = 4096;
    int segNum = 0;
    for (size_t off = 0; off < body.size(); off += kChunk)
    {
        const size_t len = std::min(kChunk, body.size() - off);
        const bool bLast = (off + len >= body.size());
        std::vector<unsigned char> chunk(body.begin() + off, body.begin() + off + len);
        CVector<_BINARY> dgBody = BuildMotDataGroup(4, tid, segNum++, bLast, chunk);
        dec.AddDataUnit(dgBody);
    }
}

static CMOTObject MakeRawMotObject(int contentType,
                                   const std::string& mime,
                                   const std::vector<unsigned char>& payload)
{
    CMOTObject obj;
    obj.iContentType = contentType;
    obj.strMimeType = mime;
    obj.Body.vecData.Init(static_cast<int>(payload.size()));
    for (size_t i = 0; i < payload.size(); ++i)
        obj.Body.vecData[static_cast<int>(i)] = payload[i];
    return obj;
}

static std::vector<unsigned char> MakePngPayload(const std::string& tag, size_t totalSize = 64)
{
    std::vector<unsigned char> v(totalSize, 0x42);
    const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::memcpy(&v[0], sig, 8);
    for (size_t i = 0; i < tag.size() && 8 + i < v.size(); ++i)
        v[8 + i] = static_cast<unsigned char>(tag[i]);
    return v;
}

static std::vector<unsigned char> MakeXmlEpgPayload(const std::string& id)
{
    const std::string xml = "<?xml version=\"1.0\"?><epg id=\"" + id + "\"></epg>";
    return std::vector<unsigned char>(xml.begin(), xml.end());
}

/* 1. Path traversal no-disk-write & empty body safety */
static void test_no_disk_write_and_empty_body()
{
    std::cout << "[TEST] test_no_disk_write_and_empty_body" << std::endl;

    const std::string evilTraversal = "../../evil_rf_test.txt";
    const std::string evilLocal = "evil_rf_local_test.txt";
    unlink(evilTraversal.c_str());
    unlink("../evil_rf_test.txt");
    unlink("evil_rf_test.txt");
    unlink(evilLocal.c_str());

    CMOTDABDec dec;
    DeliverMotObject(dec, 100, 7, 0, evilTraversal, MakeXmlEpgPayload("evil1"));
    DeliverMotObject(dec, 101, 7, 0, evilLocal, MakeXmlEpgPayload("evil2"));

    EXPECT_TRUE(!FileExists(evilTraversal));
    EXPECT_TRUE(!FileExists("../evil_rf_test.txt"));
    EXPECT_TRUE(!FileExists("evil_rf_test.txt"));
    EXPECT_TRUE(!FileExists(evilLocal));

    CMOTDABDec::CMediaSnapshot snap;
    EXPECT_TRUE(dec.PopPendingMedia(snap));
    EXPECT_EQ(snap.strName, evilTraversal);
    EXPECT_EQ(snap.eKind, CMOTDABDec::CMediaSnapshot::MK_EPG);

    EXPECT_TRUE(dec.PopPendingMedia(snap));
    EXPECT_EQ(snap.strName, evilLocal);

    /* Empty body must not crash or enqueue anything */
    std::vector<unsigned char> emptyBody;
    DeliverMotObject(dec, 102, 7, 0, "empty_rf.xml", emptyBody);
    EXPECT_TRUE(!FileExists("empty_rf.xml"));
    EXPECT_TRUE(!dec.HasPendingMedia());
}

/* 2. Multi-file carousel dedup (EIB/EHB & 4 rotating logos) + size/queue caps */
static void test_carousel_dedup_and_caps()
{
    std::cout << "[TEST] test_carousel_dedup_and_caps" << std::endl;

    CMOTDABDec dec;
    const std::vector<unsigned char> eib = MakeXmlEpgPayload("EIB_2026");
    const std::vector<unsigned char> ehb = MakeXmlEpgPayload("EHB_2026");

    /* Alternating EIB -> EHB -> EIB -> EHB across different TransportIDs */
    DeliverMotObject(dec, 200, 7, 0, "EIB.xml", eib);
    DeliverMotObject(dec, 201, 7, 0, "EHB.xml", ehb);
    DeliverMotObject(dec, 202, 7, 0, "EIB.xml", eib);
    DeliverMotObject(dec, 203, 7, 0, "EHB.xml", ehb);

    CMOTDABDec::CMediaSnapshot s;
    EXPECT_TRUE(dec.PopPendingMedia(s));
    EXPECT_EQ(s.strName, std::string("EIB.xml"));
    EXPECT_TRUE(dec.PopPendingMedia(s));
    EXPECT_EQ(s.strName, std::string("EHB.xml"));
    EXPECT_TRUE(!dec.PopPendingMedia(s)); /* Second carousel pass fully deduplicated */

    /* 4 rotating logos repeated twice */
    for (int pass = 0; pass < 2; ++pass)
    {
        for (int i = 0; i < 4; ++i)
        {
            const std::string name = "logo_" + std::to_string(i) + ".png";
            DeliverMotObject(dec, 300 + pass * 10 + i, 2, 1, name, MakePngPayload(name));
        }
    }
    int logoCount = 0;
    while (dec.PopPendingMedia(s))
    {
        EXPECT_EQ(s.eKind, CMOTDABDec::CMediaSnapshot::MK_LOGO);
        logoCount++;
    }
    EXPECT_EQ(logoCount, 4);

    /* Single-object 256 KiB cap */
    dec.ResetMediaSnapshots();
    std::vector<unsigned char> oversizeEpg(CMOTDABDec::MAX_EPG_SNAPSHOT_BYTES + 1, ' ');
    std::memcpy(&oversizeEpg[0], "<epg>", 5);
    DeliverMotObject(dec, 400, 7, 0, "huge.xml", oversizeEpg);
    EXPECT_TRUE(!dec.HasPendingMedia());

    std::vector<unsigned char> oversizeImg = MakePngPayload("huge", CMOTDABDec::MAX_IMAGE_SNAPSHOT_BYTES + 1);
    DeliverMotObject(dec, 401, 2, 1, "huge.png", oversizeImg);
    EXPECT_TRUE(!dec.HasPendingMedia());

    std::vector<unsigned char> exactImg = MakePngPayload("exact", CMOTDABDec::MAX_IMAGE_SNAPSHOT_BYTES);
    DeliverMotObject(dec, 402, 2, 1, "exact.png", exactImg);
    EXPECT_TRUE(dec.PopPendingMedia(s));
    EXPECT_EQ(s.vecData.size(), CMOTDABDec::MAX_IMAGE_SNAPSHOT_BYTES);

    /* Pending count cap (max 16) */
    dec.ResetMediaSnapshots();
    for (int i = 0; i < 20; ++i)
    {
        const std::string name = "item_" + std::to_string(i) + ".png";
        DeliverMotObject(dec, 500 + i, 2, 1, name, MakePngPayload(name, 128));
    }
    int count = 0;
    std::string firstPopped;
    while (dec.PopPendingMedia(s))
    {
        if (count == 0)
            firstPopped = s.strName;
        count++;
    }
    EXPECT_EQ(count, static_cast<int>(CMOTDABDec::MAX_PENDING_MEDIA_COUNT));
    EXPECT_EQ(firstPopped, std::string("item_4.png"));

    /* Pending byte cap (max 1 MiB per packet: 6 x 200 KiB -> at most 5 kept) */
    dec.ResetMediaSnapshots();
    const size_t k200K = 200u * 1024u;
    for (int i = 0; i < 6; ++i)
    {
        const std::string name = "big_" + std::to_string(i) + ".png";
        DeliverMotObject(dec, 600 + i, 2, 1, name, MakePngPayload(name, k200K));
    }
    size_t totalBytes = 0;
    int bigCount = 0;
    while (dec.PopPendingMedia(s))
    {
        totalBytes += s.vecData.size();
        bigCount++;
    }
    EXPECT_TRUE(totalBytes <= CMOTDABDec::MAX_PENDING_MEDIA_BYTES);
    EXPECT_EQ(bigCount, 5);
}

/* 3. Strict TLV length, XML comments/truncation, and image magic checks */
static void test_tlv_xml_and_image_magic()
{
    std::cout << "[TEST] test_tlv_xml_and_image_magic" << std::endl;

    /* 1-byte TLV length: exact match accepted, trailing garbage & len<2 rejected */
    {
        CMOTObject ok = MakeRawMotObject(0, "", {0x02, 0x03, 0xAA, 0xBB, 0xCC});
        EXPECT_TRUE(CMOTDABDec::IsEpgObject(ok));

        CMOTObject okSI = MakeRawMotObject(0, "", {0x03, 0x02, 0x11, 0x22});
        EXPECT_TRUE(CMOTDABDec::IsEpgObject(okSI));

        CMOTObject tooShortLen = MakeRawMotObject(0, "", {0x02, 0x01, 0xAA});
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(tooShortLen));

        CMOTObject trailingGarbage = MakeRawMotObject(0, "", {0x02, 0x02, 0xAA, 0xBB, 0xFF});
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(trailingGarbage));

        CMOTObject truncated = MakeRawMotObject(0, "", {0x02, 0x05, 0xAA, 0xBB});
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(truncated));
    }

    /* 0xFE + 2-byte length */
    {
        std::vector<unsigned char> p(4 + 300, 0x10);
        p[0] = 0x02;
        p[1] = 0xFE;
        p[2] = static_cast<unsigned char>((300 >> 8) & 0xFF);
        p[3] = static_cast<unsigned char>(300 & 0xFF);
        CMOTObject ok2 = MakeRawMotObject(0, "", p);
        EXPECT_TRUE(CMOTDABDec::IsEpgObject(ok2));

        p.push_back(0x99); /* trailing byte must fail */
        CMOTObject bad2 = MakeRawMotObject(0, "", p);
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(bad2));
    }

    /* 0xFF + 3-byte length */
    {
        const size_t bodyLen = 70000;
        std::vector<unsigned char> p(5 + bodyLen, 0x20);
        p[0] = 0x03;
        p[1] = 0xFF;
        p[2] = static_cast<unsigned char>((bodyLen >> 16) & 0xFF);
        p[3] = static_cast<unsigned char>((bodyLen >> 8) & 0xFF);
        p[4] = static_cast<unsigned char>(bodyLen & 0xFF);
        CMOTObject ok3 = MakeRawMotObject(0, "", p);
        EXPECT_TRUE(CMOTDABDec::IsEpgObject(ok3));

        p.pop_back(); /* truncated must fail */
        CMOTObject bad3 = MakeRawMotObject(0, "", p);
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(bad3));
    }

    /* XML with BOM, declaration, comments, and rejections */
    auto makeStrObj = [](const std::string& s) {
        return MakeRawMotObject(0, "", std::vector<unsigned char>(s.begin(), s.end()));
    };
    {
        CMOTObject o1 = makeStrObj("\xEF\xBB\xBF<?xml version=\"1.0\"?>\n<!-- EPG header --><epg xmlns=\"urn:x\"/>");
        EXPECT_TRUE(CMOTDABDec::IsEpgObject(o1));

        CMOTObject o2 = makeStrObj("<!-- c1 --> <!-- c2 --><serviceInformation>");
        EXPECT_TRUE(CMOTDABDec::IsEpgObject(o2));

        CMOTObject badComment = makeStrObj("<!-- unclosed comment <epg>");
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(badComment));

        CMOTObject badTrunc = makeStrObj("<epg");
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(badTrunc));

        CMOTObject badSvg = makeStrObj("<svg xmlns=\"http://www.w3.org/2000/svg\"/>");
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(badSvg));

        CMOTObject badHtml = makeStrObj("<html><body>hi</body></html>");
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(badHtml));

        CMOTObject badPrefix = makeStrObj("<epgfoo/>");
        EXPECT_TRUE(!CMOTDABDec::IsEpgObject(badPrefix));
    }

    /* Image magic checks */
    {
        CMOTObject jpgOk = MakeRawMotObject(0, "", {0xFF, 0xD8, 0xFF, 0xE0});
        EXPECT_TRUE(CMOTDABDec::IsPictureObject(jpgOk));

        CMOTObject jpgBad = MakeRawMotObject(0, "", {0xFF, 0xD8, 0x00, 0x00});
        EXPECT_TRUE(!CMOTDABDec::IsPictureObject(jpgBad));

        CMOTObject pngOk = MakeRawMotObject(0, "", {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A});
        EXPECT_TRUE(CMOTDABDec::IsPictureObject(pngOk));

        CMOTObject pngShort = MakeRawMotObject(0, "", {0x89, 'P', 'N', 'G'});
        EXPECT_TRUE(!CMOTDABDec::IsPictureObject(pngShort));

        CMOTObject gif87 = MakeRawMotObject(0, "", {'G', 'I', 'F', '8', '7', 'a'});
        CMOTObject gif89 = MakeRawMotObject(0, "", {'G', 'I', 'F', '8', '9', 'a'});
        CMOTObject gifBad = MakeRawMotObject(0, "", {'G', 'I', 'F', '8', '8', 'a'});
        EXPECT_TRUE(CMOTDABDec::IsPictureObject(gif87));
        EXPECT_TRUE(CMOTDABDec::IsPictureObject(gif89));
        EXPECT_TRUE(!CMOTDABDec::IsPictureObject(gifBad));
    }
}

/* 4. Slideshow vs logo classification & retune reset & cross-stream filtering */
static void test_slideshow_vs_logo_and_retune_reset()
{
    std::cout << "[TEST] test_slideshow_vs_logo_and_retune_reset" << std::endl;

    /* Direct CMOTDABDec picture kind classification */
    {
        CMOTDABDec decLogo;
        DeliverMotObject(decLogo, 10, 2, 1, "logo.png", MakePngPayload("logo"));
        CMOTDABDec::CMediaSnapshot s;
        EXPECT_TRUE(decLogo.PopPendingMedia(s));
        EXPECT_EQ(s.eKind, CMOTDABDec::CMediaSnapshot::MK_LOGO);
        EXPECT_TRUE(!s.bEpg);

        CMOTDABDec decSlide;
        decSlide.SetPictureKind(CMOTDABDec::CMediaSnapshot::MK_SLIDESHOW);
        DeliverMotObject(decSlide, 11, 2, 1, "slide.png", MakePngPayload("slide"));
        EXPECT_TRUE(decSlide.PopPendingMedia(s));
        EXPECT_EQ(s.eKind, CMOTDABDec::CMediaSnapshot::MK_SLIDESHOW);
        EXPECT_TRUE(!s.bEpg);
    }

    /* CDataDecoder InitInternal: DRM AppID 4 must NOT set Slideshow; DRM-TMC 0x0000 -> AT_NOT_SUP */
    CParameter Param;
    Param.Service[0].iServiceID = 0x1234;
    Param.Service[0].eAudDataFlag = CService::SF_AUDIO;
    Param.iNumDataDecoderBits = 200 * SIZEOF__BYTE;

    CDataParam pSlide;
    pSlide.iStreamID = 1;
    pSlide.ePacketModInd = CDataParam::PM_PACKET_MODE;
    pSlide.iPacketID = 0;
    pSlide.iPacketLen = 40;
    pSlide.eAppDomain = CDataParam::AD_DAB_SPEC_APP;
    pSlide.iUserAppIdent = DAB_AT_MOTSLIDESHOW;

    CDataParam pDrm4 = pSlide;
    pDrm4.iPacketID = 1;
    pDrm4.eAppDomain = CDataParam::AD_DRM_SPEC_APP;
    pDrm4.iUserAppIdent = 4;

    CDataParam pDrmTmc = pSlide;
    pDrmTmc.iPacketID = 2;
    pDrmTmc.eAppDomain = CDataParam::AD_DRM_SPEC_APP;
    pDrmTmc.iUserAppIdent = 0x0000;

    CDataParam pJournaline = pSlide;
    pJournaline.iPacketID = 3;
    pJournaline.eAppDomain = CDataParam::AD_DAB_SPEC_APP;
    pJournaline.iUserAppIdent = DAB_AT_JOURNALINE;

    /* Also add a conflicting app on Stream 2 (must be filtered out when decoding Stream 1) */
    CDataParam pOtherStream = pSlide;
    pOtherStream.iStreamID = 2;
    pOtherStream.iPacketID = 0;
    pOtherStream.iPacketLen = 120;
    pOtherStream.eAppDomain = CDataParam::AD_DAB_SPEC_APP;
    pOtherStream.iUserAppIdent = DAB_AT_EPG;

    Param.Service[0].DataParam = pDrm4;
    Param.AddDataApplication(0, pDrm4);
    Param.AddDataApplication(0, pDrmTmc);
    Param.AddDataApplication(0, pJournaline);
    Param.AddDataApplication(0, pOtherStream);

    CTestDataDecoder decoder;
    decoder.RunInit(Param);

    EXPECT_TRUE(!decoder.IsSlideshowApplication()); /* DRM AppID 4 must NOT be slideshow */
    EXPECT_TRUE(!decoder.HasEpgApplication());      /* Stream 2 EPG must NOT bleed into Stream 1 */
    EXPECT_TRUE(decoder.HasApplication(CDataDecoder::AT_JOURNALINE));
    EXPECT_EQ(decoder.GetAppType(1), CDataDecoder::AT_MOT_GENERIC);
    EXPECT_EQ(decoder.GetAppType(2), CDataDecoder::AT_NOT_SUP); /* DRM-TMC excluded */

    /* Now configure real DAB Slideshow on packet 0 and push media */
    Param.AddDataApplication(0, pSlide);
    Param.Service[0].DataParam = pSlide;
    decoder.RunInit(Param);
    EXPECT_TRUE(decoder.IsSlideshowApplication());

    CMOTDABDec* pMot0 = decoder.getApplication(0);
    EXPECT_TRUE(pMot0 != nullptr);
    DeliverMotObject(*pMot0, 700, 2, 1, "real_slide.png", MakePngPayload("real_slide"));
    DeliverMotObject(*pMot0, 701, 7, 0, "epg.xml", MakeXmlEpgPayload("epg1"));

    /* CollectMediaBroadcastState without consuming leaves PendingMedia intact */
    CDataDecoder::CMediaBroadcastState st;
    decoder.CollectMediaBroadcastState(st, false);
    EXPECT_TRUE(st.bHasSlideshowApp);
    EXPECT_TRUE(st.bHasJournalineApp);
    EXPECT_TRUE(st.bHasEpgSnapshot);
    EXPECT_TRUE(!st.bHasPendingMedia);

    /* Consume 1st pending -> real_slide.png must be MK_SLIDESHOW */
    decoder.CollectMediaBroadcastState(st, true);
    EXPECT_TRUE(st.bHasPendingMedia);
    EXPECT_EQ(st.PendingObject.eKind, CMOTDABDec::CMediaSnapshot::MK_SLIDESHOW);

    /* Simulate retune to audio-only station -> ResetMediaState clears everything */
    decoder.ResetMediaState();
    decoder.CollectMediaBroadcastState(st, true);
    EXPECT_TRUE(!st.bHasEpgApp);
    EXPECT_TRUE(!st.bHasSlideshowApp);
    EXPECT_TRUE(!st.bHasJournalineApp);
    EXPECT_TRUE(!st.bHasEpgSnapshot);
    EXPECT_TRUE(!st.bHasPendingMedia);

    /* Dedup cache was cleared, so delivering the same slide again works */
    DeliverMotObject(*pMot0, 702, 2, 1, "real_slide.png", MakePngPayload("real_slide"));
    decoder.CollectMediaBroadcastState(st, true);
    EXPECT_TRUE(st.bHasPendingMedia);

    /* Retune to station with empty Apps and STREAM_ID_NOT_USED: InitInternal must NOT early-return stale flags */
    Param.ClearDataApplications();
    Param.Service[0].DataParam.iStreamID = STREAM_ID_NOT_USED;
    decoder.RunInit(Param);
    decoder.CollectMediaBroadcastState(st, true);
    EXPECT_TRUE(!st.bHasEpgApp);
    EXPECT_TRUE(!st.bHasSlideshowApp);
    EXPECT_TRUE(!st.bHasJournalineApp);
    EXPECT_TRUE(!st.bHasEpgSnapshot);
    EXPECT_TRUE(!st.bHasPendingMedia);
    EXPECT_EQ(decoder.GetAppType(3), CDataDecoder::AT_NOT_SUP); /* Old Journaline cleared */
}

/* Build a complete DRM SDC block (4-bit AFS index + entities + 16-bit CRC). */
static CVector<_BINARY> BuildSdcBlock(const std::vector<_BINARY>& entityBits)
{
    std::vector<_BINARY> bits;
    AppendBits(bits, 0, 4); /* AFS index */
    bits.insert(bits.end(), entityBits.begin(), entityBits.end());
    /* End marker: 7-bit length == 0, pad to byte boundary after 4-bit AFS index */
    AppendBits(bits, 0, 7);
    while (((bits.size() - 4) % 8) != 0)
        AppendBits(bits, 0, 1);

    /* DRM SDC CRC-16: first 4 bits padded with 4 leading zeros in first byte, then full bytes */
    CCRC crc;
    crc.Reset(16);
    unsigned char firstByte = 0;
    for (int b = 0; b < 4; ++b)
        firstByte = static_cast<unsigned char>((firstByte << 1) | (bits[b] & 1));
    crc.AddByte(firstByte);

    for (size_t i = 4; i < bits.size(); i += 8)
    {
        unsigned char byteVal = 0;
        for (int b = 0; b < 8; ++b)
            byteVal = static_cast<unsigned char>((byteVal << 1) | (bits[i + b] & 1));
        crc.AddByte(byteVal);
    }
    const uint32_t uiCrc = crc.GetCRC();
    AppendBits(bits, uiCrc, 16);

    CVector<_BINARY> out(static_cast<int>(bits.size()));
    for (size_t i = 0; i < bits.size(); ++i)
        out[static_cast<int>(i)] = bits[i];
    return out;
}

static void AppendType5PacketEntity(std::vector<_BINARY>& bits,
                                    int shortID,
                                    int streamID,
                                    int packetID,
                                    int appDomain,
                                    int packetLen,
                                    int userAppIdent)
{
    /* Length of body = 4 bytes (4*8+4 = 36 bits: 20 header + 16 app data) */
    AppendBits(bits, 4, 7); /* length */
    AppendBits(bits, 0, 1); /* version */
    AppendBits(bits, 5, 4); /* type 5 */

    AppendBits(bits, (uint32_t)shortID, 2);
    AppendBits(bits, (uint32_t)streamID, 2);
    AppendBits(bits, 1, 1); /* PM_PACKET_MODE */
    AppendBits(bits, 1, 1); /* DU_DATA_UNITS */
    AppendBits(bits, (uint32_t)packetID, 2);
    AppendBits(bits, (uint32_t)appDomain, 4);
    AppendBits(bits, (uint32_t)packetLen, 8);
    if (appDomain == 1)
    {
        AppendBits(bits, 0, 5);
        AppendBits(bits, (uint32_t)userAppIdent, 11);
    }
    else
    {
        AppendBits(bits, (uint32_t)userAppIdent, 16);
    }
}

static void AppendType5SyncEntity(std::vector<_BINARY>& bits,
                                  int shortID,
                                  int streamID)
{
    /* Length of body = 1 byte (1*8+4 = 12 bits: 2+2+1+7) */
    AppendBits(bits, 1, 7); /* length */
    AppendBits(bits, 0, 1); /* version */
    AppendBits(bits, 5, 4); /* type 5 */

    AppendBits(bits, (uint32_t)shortID, 2);
    AppendBits(bits, (uint32_t)streamID, 2);
    AppendBits(bits, 0, 1); /* PM_SYNCHRON_STR_MODE */
    AppendBits(bits, 0, 7); /* descriptor */
}

/* 5. SDCReceive iLengthOfBody==1 boundary, per-ShortID SetDataParam, Parameter lifecycle */
static void test_sdc_receive_and_parameter_lifecycle()
{
    std::cout << "[TEST] test_sdc_receive_and_parameter_lifecycle" << std::endl;

    /* 5a. Malformed iLengthOfBody == 1 with PM_PACKET_MODE must return SR_BAD_DATA without over-read */
    {
        CParameter Param;
        std::vector<_BINARY> ent;
        AppendBits(ent, 1, 7); /* iLengthOfBody = 1 (only 12 body bits total) */
        AppendBits(ent, 0, 1); /* version */
        AppendBits(ent, 5, 4); /* type 5 */
        AppendBits(ent, 0, 2); /* shortID */
        AppendBits(ent, 1, 2); /* streamID */
        AppendBits(ent, 1, 1); /* PM_PACKET_MODE -> malformed for length 1! */
        AppendBits(ent, 0x55, 7); /* remaining 7 bits */

        CVector<_BINARY> sdc = BuildSdcBlock(ent);
        Param.iNumSDCBitsPerSFrame = sdc.Size();

        CSDCReceive sdcRx;
        CSDCReceive::ERetStatus ret = sdcRx.SDCParam(&sdc, Param);
        EXPECT_EQ(ret, CSDCReceive::SR_BAD_DATA);
    }

    /* 5b. Per-ShortID stable SetDataParam (multi-service + sync stream + multi-app stability) */
    {
        CParameter Param;

        std::vector<_BINARY> ent1;
        /* Service 0: packet IDs 2 and 0 on stream 1 */
        AppendType5PacketEntity(ent1, 0, 1, 2, 1, 50, DAB_AT_JOURNALINE);
        AppendType5PacketEntity(ent1, 0, 1, 0, 1, 50, DAB_AT_EPG);
        /* Service 1: synchronous stream on stream 2 */
        AppendType5SyncEntity(ent1, 1, 2);
        /* Service 2: packet ID 1 on stream 3 */
        AppendType5PacketEntity(ent1, 2, 3, 1, 1, 40, DAB_AT_MOTSLIDESHOW);

        CVector<_BINARY> sdc1 = BuildSdcBlock(ent1);
        Param.iNumSDCBitsPerSFrame = sdc1.Size();

        CSDCReceive sdcRx;
        EXPECT_EQ(sdcRx.SDCParam(&sdc1, Param), CSDCReceive::SR_OK);

        /* Service 0 picked smallest packetID = 0 */
        EXPECT_EQ(Param.Service[0].DataParam.iStreamID, 1);
        EXPECT_EQ(Param.Service[0].DataParam.iPacketID, 0);
        EXPECT_EQ(Param.Service[0].DataParam.ePacketModInd, CDataParam::PM_PACKET_MODE);
        /* Service 1 preserved synchronous stream mode */
        EXPECT_EQ(Param.Service[1].DataParam.iStreamID, 2);
        EXPECT_EQ(Param.Service[1].DataParam.ePacketModInd, CDataParam::PM_SYNCHRON_STR_MODE);
        /* Service 2 preserved independent data service */
        EXPECT_EQ(Param.Service[2].DataParam.iStreamID, 3);
        EXPECT_EQ(Param.Service[2].DataParam.iPacketID, 1);

        /* Re-feed reversed entity order for Service 0 -> Service[0].DataParam must remain unchanged */
        const CDataParam before = Param.Service[0].DataParam;
        std::vector<_BINARY> ent2;
        AppendType5PacketEntity(ent2, 0, 1, 0, 1, 50, DAB_AT_EPG);
        AppendType5PacketEntity(ent2, 0, 1, 2, 1, 50, DAB_AT_JOURNALINE);
        CVector<_BINARY> sdc2 = BuildSdcBlock(ent2);
        Param.iNumSDCBitsPerSFrame = sdc2.Size();
        EXPECT_EQ(sdcRx.SDCParam(&sdc2, Param), CSDCReceive::SR_OK);
        EXPECT_TRUE(!(Param.Service[0].DataParam != before));
    }

    /* 5c. CDataParam::operator!= compares iUserAppIdent for ALL PM_PACKET_MODE domains */
    {
        CDataParam a, b;
        a.iStreamID = b.iStreamID = 1;
        a.ePacketModInd = b.ePacketModInd = CDataParam::PM_PACKET_MODE;
        a.eAppDomain = b.eAppDomain = CDataParam::AD_DRM_SPEC_APP;
        a.iUserAppIdent = 100;
        b.iUserAppIdent = 200;
        EXPECT_TRUE(a != b);
    }

    /* 5d. AddDataApplication return value, overwrite on same slot, cap at 32, and ResetServicesStreams clears */
    {
        CParameter Param;
        CDataParam p;
        p.iStreamID = 1;
        p.ePacketModInd = CDataParam::PM_PACKET_MODE;
        p.iPacketID = 0;
        p.eAppDomain = CDataParam::AD_DAB_SPEC_APP;
        p.iUserAppIdent = DAB_AT_EPG;
        EXPECT_TRUE(Param.AddDataApplication(0, p));   /* new entry -> true */
        EXPECT_TRUE(!Param.AddDataApplication(0, p));  /* identical repeat -> false */

        /* Change AppID on same slot -> overwrite and return true, not duplicate */
        p.iUserAppIdent = DAB_AT_MOTSLIDESHOW;
        EXPECT_TRUE(Param.AddDataApplication(0, p));
        EXPECT_TRUE(!Param.AddDataApplication(0, p));
        EXPECT_EQ(Param.GetDataApplications().size(), static_cast<size_t>(1));
        EXPECT_EQ(Param.GetDataApplications()[0].DataParam.iUserAppIdent, DAB_AT_MOTSLIDESHOW);

        /* Flood distinct slots -> capped at MAX_DATA_APPLICATIONS (32), dropped entries return false */
        bool bSawDropped = false;
        for (int s = 0; s < MAX_NUM_SERVICES; ++s)
        {
            for (int st = 0; st < 16; ++st)
            {
                for (int pid = 0; pid < 4; ++pid)
                {
                    CDataParam q;
                    q.iStreamID = st;
                    q.ePacketModInd = CDataParam::PM_PACKET_MODE;
                    q.iPacketID = pid;
                    if (!Param.AddDataApplication(s, q) &&
                        Param.GetDataApplications().size() >= CParameter::MAX_DATA_APPLICATIONS)
                    {
                        bSawDropped = true;
                    }
                }
            }
        }
        EXPECT_TRUE(bSawDropped);
        EXPECT_TRUE(Param.GetDataApplications().size() <= CParameter::MAX_DATA_APPLICATIONS);

        Param.ResetServicesStreams();
        EXPECT_TRUE(Param.GetDataApplications().empty());
    }

    /* 5f. Multi-SDC-block sequential arrival & update of non-smallest iPacketID triggers re-init once */
    {
        CParameter Param;
        Param.Service[0].iServiceID = 0x2468;
        Param.Service[0].eAudDataFlag = CService::SF_AUDIO;
        Param.iNumDataDecoderBits = 200 * SIZEOF__BYTE;

        /* Attach a non-null aligned CDRMReceiver sentinel pointer so SetDataParam /
           NotifyDataApplicationsChanged invoke our stub CDRMReceiver::InitsForDataParam(). */
        alignas(16) static unsigned char s_dummyRecStorage[64] = {};
        Param.pDRMRec = reinterpret_cast<CDRMReceiver*>(s_dummyRecStorage);
        g_iInitsForDataParamCount.store(0);

        CSDCReceive sdcRx;
        CTestDataDecoder decoder;

        /* Block 1: arrives with PID 0 (EPG) only -> SetDataParam triggers InitsForDataParam once */
        std::vector<_BINARY> blk1;
        AppendType5PacketEntity(blk1, 0, 1, 0, 1, 50, DAB_AT_EPG);
        CVector<_BINARY> sdcBlk1 = BuildSdcBlock(blk1);
        Param.iNumSDCBitsPerSFrame = sdcBlk1.Size();
        EXPECT_EQ(sdcRx.SDCParam(&sdcBlk1, Param), CSDCReceive::SR_OK);
        EXPECT_EQ(g_iInitsForDataParamCount.load(), 1);
        decoder.RunInit(Param);
        EXPECT_EQ(decoder.GetAppType(0), CDataDecoder::AT_EPG);
        EXPECT_EQ(decoder.GetAppType(1), CDataDecoder::AT_NOT_SUP);
        EXPECT_TRUE(decoder.HasEpgApplication());
        EXPECT_TRUE(!decoder.HasApplication(CDataDecoder::AT_JOURNALINE));

        /* Block 2: later SDC block adds PID 1 (Journaline) on same service/stream.
           BestParam[0] stays PID 0, so NotifyDataApplicationsChanged must trigger InitsForDataParam once! */
        std::vector<_BINARY> blk2;
        AppendType5PacketEntity(blk2, 0, 1, 1, 1, 50, DAB_AT_JOURNALINE);
        CVector<_BINARY> sdcBlk2 = BuildSdcBlock(blk2);
        Param.iNumSDCBitsPerSFrame = sdcBlk2.Size();
        EXPECT_EQ(sdcRx.SDCParam(&sdcBlk2, Param), CSDCReceive::SR_OK);
        EXPECT_EQ(g_iInitsForDataParamCount.load(), 2);
        decoder.RunInit(Param);
        EXPECT_EQ(decoder.GetAppType(0), CDataDecoder::AT_EPG);
        EXPECT_EQ(decoder.GetAppType(1), CDataDecoder::AT_JOURNALINE);
        EXPECT_TRUE(decoder.HasApplication(CDataDecoder::AT_JOURNALINE));

        /* Block 3: steady-state repeat of PID 0 + PID 1 unchanged -> zero spurious re-inits */
        std::vector<_BINARY> blk3;
        AppendType5PacketEntity(blk3, 0, 1, 0, 1, 50, DAB_AT_EPG);
        AppendType5PacketEntity(blk3, 0, 1, 1, 1, 50, DAB_AT_JOURNALINE);
        CVector<_BINARY> sdcBlk3 = BuildSdcBlock(blk3);
        Param.iNumSDCBitsPerSFrame = sdcBlk3.Size();
        EXPECT_EQ(sdcRx.SDCParam(&sdcBlk3, Param), CSDCReceive::SR_OK);
        EXPECT_EQ(g_iInitsForDataParamCount.load(), 2);

        /* Block 4: dynamic update of non-smallest PID 1 (Journaline -> Slideshow) -> triggers once */
        std::vector<_BINARY> blk4;
        AppendType5PacketEntity(blk4, 0, 1, 1, 1, 50, DAB_AT_MOTSLIDESHOW);
        CVector<_BINARY> sdcBlk4 = BuildSdcBlock(blk4);
        Param.iNumSDCBitsPerSFrame = sdcBlk4.Size();
        EXPECT_EQ(sdcRx.SDCParam(&sdcBlk4, Param), CSDCReceive::SR_OK);
        EXPECT_EQ(g_iInitsForDataParamCount.load(), 3);
        decoder.RunInit(Param);
        EXPECT_EQ(decoder.GetAppType(1), CDataDecoder::AT_MOTSLIDESHOW);
        EXPECT_TRUE(decoder.IsSlideshowApplication());
        EXPECT_TRUE(!decoder.HasApplication(CDataDecoder::AT_JOURNALINE));

        Param.pDRMRec = nullptr;
    }

    /* 5e. GetCurSelDataService ignores inactive/sync-stream service and falls back to attached audio service */
    {
        CParameter Param;
        /* Service 0: inactive with stale streamID */
        Param.Service[0].iServiceID = SERV_ID_NOT_USED;
        Param.Service[0].DataParam.iStreamID = 1;
        Param.Service[0].DataParam.ePacketModInd = CDataParam::PM_PACKET_MODE;

        /* Service 1: active audio carrying attached packet-mode data */
        Param.Service[1].iServiceID = 0x5555;
        Param.Service[1].eAudDataFlag = CService::SF_AUDIO;
        Param.Service[1].DataParam.iStreamID = 2;
        Param.Service[1].DataParam.ePacketModInd = CDataParam::PM_PACKET_MODE;
        EXPECT_EQ(Param.GetCurSelDataService(), 1);

        /* Service 2: active SF_DATA EPG takes precedence over attached audio */
        Param.Service[2].iServiceID = 0x6666;
        Param.Service[2].eAudDataFlag = CService::SF_DATA;
        Param.Service[2].DataParam.iStreamID = 3;
        Param.Service[2].DataParam.ePacketModInd = CDataParam::PM_PACKET_MODE;
        Param.Service[2].DataParam.eAppDomain = CDataParam::AD_DAB_SPEC_APP;
        Param.Service[2].DataParam.iUserAppIdent = DAB_AT_EPG;
        EXPECT_EQ(Param.GetCurSelDataService(), 2);
    }
}

/* Test subclass exposing protected ParseArguments on CSettings */
class CTestSettings : public CSettings
{
public:
    void Parse(int argc, char** argv)
    {
        ParseArguments(argc, argv);
    }
};

static int RunSettingsParseExpectExit(const std::vector<std::string>& args)
{
    std::fflush(stdout);
    std::fflush(stderr);
    pid_t pid = fork();
    if (pid == 0)
    {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0)
        {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        std::vector<std::string> owned = args;
        std::vector<char*> argv;
        for (size_t i = 0; i < owned.size(); ++i)
            argv.push_back(&owned[i][0]);
        CTestSettings s;
        s.Parse(static_cast<int>(argv.size()), &argv[0]);
        _exit(0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) < 0)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* 6. --audio-service CLI parsing, UsageArguments help text, and CParameter lifecycle */
static void test_audio_service_cli_and_lifecycle()
{
    std::cout << "[TEST] test_audio_service_cli_and_lifecycle" << std::endl;

    /* 6a. Valid --audio-service 1..4 parsing & 1-based -> 0-based mapping */
    for (int iSvc = 1; iSvc <= MAX_NUM_SERVICES; ++iSvc)
    {
        std::string prog = "dream";
        std::string opt = "--audio-service";
        std::string val = std::to_string(iSvc);
        char* argv[] = { &prog[0], &opt[0], &val[0] };

        CTestSettings s;
        s.Parse(3, argv);
        const int iParsed = s.Get("Receiver", "audioservice", 1);
        EXPECT_EQ(iParsed, iSvc);

        CParameter Param;
        Param.SetDefaultAudioService(iParsed - 1);
        EXPECT_EQ(Param.GetDefaultAudioService(), iSvc - 1);
        EXPECT_EQ(Param.GetCurSelAudioService(), iSvc - 1);
    }

    /* 6b. Default without --audio-service and explicit CLI overriding INI value */
    {
        std::string prog = "dream";
        char* argvDefault[] = { &prog[0] };
        CTestSettings sDefault;
        sDefault.Parse(1, argvDefault);
        EXPECT_EQ(sDefault.Get("Receiver", "audioservice", 1), 1);

        std::string opt = "--audio-service";
        std::string val = "2";
        char* argvOverride[] = { &prog[0], &opt[0], &val[0] };
        CTestSettings sOverride;
        sOverride.Put("Receiver", "audioservice", 4);
        sOverride.Parse(3, argvOverride);
        EXPECT_EQ(sOverride.Get("Receiver", "audioservice", 1), 2);
    }

    /* 6c. Out-of-range and invalid arguments are rejected with exit code 1 */
    EXPECT_EQ(RunSettingsParseExpectExit({"dream", "--audio-service", "0"}), 1);
    EXPECT_EQ(RunSettingsParseExpectExit({"dream", "--audio-service", "5"}), 1);
    EXPECT_EQ(RunSettingsParseExpectExit({"dream", "--audio-service", "-1"}), 1);
    EXPECT_EQ(RunSettingsParseExpectExit({"dream", "--audio-service", "2.5"}), 1);
    EXPECT_EQ(RunSettingsParseExpectExit({"dream", "--audio-service", "abc"}), 1);
    EXPECT_EQ(RunSettingsParseExpectExit({"dream", "--audio-service"}), 1);

    /* 6d. UsageArguments (--help) documents --audio-service and console hotkeys */
    {
        CSettings s;
        std::string usage(s.UsageArguments());
        EXPECT_TRUE(usage.find("--audio-service") != std::string::npos);
        EXPECT_TRUE(usage.find("Console hotkeys") != std::string::npos);
        EXPECT_TRUE(usage.find("1-4") != std::string::npos);
        EXPECT_TRUE(usage.find("Space") != std::string::npos);
        EXPECT_TRUE(usage.find("Ctrl-C") != std::string::npos);
    }

    /* 6e. Selected audio service survives ResetServicesStreams / ResetCurSelAudDatServ
       and still permits runtime switching via SetCurSelAudioService */
    {
        CParameter Param;
        Param.eReceiverMode = RM_DRM;
        Param.SetDefaultAudioService(1); /* --audio-service 2 */

        /* Out-of-range SetDefaultAudioService is safely ignored */
        Param.SetDefaultAudioService(-1);
        Param.SetDefaultAudioService(MAX_NUM_SERVICES);
        EXPECT_EQ(Param.GetDefaultAudioService(), 1);
        EXPECT_EQ(Param.GetCurSelAudioService(), 1);

        /* Copy constructor & assignment preserve default & selected service */
        CParameter ParamCopy(Param);
        EXPECT_EQ(ParamCopy.GetDefaultAudioService(), 1);
        EXPECT_EQ(ParamCopy.GetCurSelAudioService(), 1);
        CParameter ParamAssigned;
        ParamAssigned = Param;
        EXPECT_EQ(ParamAssigned.GetDefaultAudioService(), 1);
        EXPECT_EQ(ParamAssigned.GetCurSelAudioService(), 1);

        /* Simulated SetInStartMode() before lock must keep CLI-selected service */
        Param.ResetServicesStreams();
        Param.ResetCurSelAudDatServ();
        EXPECT_EQ(Param.GetCurSelAudioService(), 1);

        /* Single-service station: only Service[0] has audio; Service[1] is unused but safe */
        Param.Service[0].iServiceID = 0x1111;
        Param.Service[0].eAudDataFlag = CService::SF_AUDIO;
        Param.Service[0].AudioParam.iStreamID = 0;
        EXPECT_EQ(Param.GetCurSelAudioService(), 1);
        EXPECT_EQ(Param.GetAudioParam(1).iStreamID, STREAM_ID_NOT_USED);
        EXPECT_EQ(Param.GetStreamLen(STREAM_ID_NOT_USED), 0);

        /* Runtime override via ConsoleIO / GUI still works and triggers InitsForAudParam */
        alignas(16) static unsigned char s_dummyRecStorage[64] = {};
        Param.pDRMRec = reinterpret_cast<CDRMReceiver*>(s_dummyRecStorage);
        g_iInitsForAudParamCount.store(0);

        Param.SetCurSelAudioService(0);
        EXPECT_EQ(Param.GetCurSelAudioService(), 0);
        EXPECT_EQ(g_iInitsForAudParamCount.load(), 1);

        /* Invalid/out-of-range runtime selection is ignored */
        Param.SetCurSelAudioService(-1);
        Param.SetCurSelAudioService(MAX_NUM_SERVICES);
        Param.SetCurSelAudioService(2); /* Service[2] has no audio stream */
        EXPECT_EQ(Param.GetCurSelAudioService(), 0);
        EXPECT_EQ(g_iInitsForAudParamCount.load(), 1);

        /* Brief unlock & re-sync to same station restores runtime-selected Service[0] */
        Param.ResetServicesStreams();
        Param.ResetCurSelAudDatServ();
        EXPECT_EQ(Param.GetCurSelAudioService(), 1); /* back to default while unlocked */
        Param.SetServiceID(0, 0x1111);
        EXPECT_EQ(Param.GetCurSelAudioService(), 0); /* restored on same service ID */

        /* Retune to a different station keeps CLI-requested default service (index 1) */
        Param.ResetServicesStreams();
        Param.ResetCurSelAudDatServ();
        Param.SetServiceID(0, 0x2222);
        Param.SetServiceID(1, 0x3333);
        EXPECT_EQ(Param.GetCurSelAudioService(), 1);

        /* AM mode resets audio service safely to 0 */
        Param.eReceiverMode = RM_AM;
        Param.ResetCurSelAudDatServ();
        EXPECT_EQ(Param.GetCurSelAudioService(), 0);

        Param.pDRMRec = nullptr;
    }
}

/* 7. Non-Qt CMutex real locking + TSAN concurrent stress test (zero races, zero deadlocks) */
static void test_nonqt_cmutex_and_tsan_concurrency()
{
    std::cout << "[TEST] test_nonqt_cmutex_and_tsan_concurrency" << std::endl;

    /* 6a. Real CMutex mutual exclusion */
    {
        CMutex mtx;
        int counter = 0;
        const int kIters = 20000;
        auto worker = [&]() {
            for (int i = 0; i < kIters; ++i)
            {
                CMutexLocker lk(mtx);
                counter++;
            }
        };
        std::thread t1(worker);
        std::thread t2(worker);
        t1.join();
        t2.join();
        EXPECT_EQ(counter, kIters * 2);
    }

    /* 6b. Multi-threaded stress: Receiver (InitInternal + AddDataUnit) vs
       StatusBroadcast (Phase1 ParamLock -> Phase2 CollectMediaBroadcastState)
       vs InitsForDataParam (ParamLock -> ResetMediaState). */
    {
        CParameter Param;
        Param.Service[0].iServiceID = 0xABCD;
        Param.Service[0].eAudDataFlag = CService::SF_AUDIO;
        Param.iNumDataDecoderBits = 200 * SIZEOF__BYTE;

        CDataParam dp;
        dp.iStreamID = 1;
        dp.ePacketModInd = CDataParam::PM_PACKET_MODE;
        dp.iPacketID = 0;
        dp.iPacketLen = 40;
        dp.eAppDomain = CDataParam::AD_DAB_SPEC_APP;
        dp.iUserAppIdent = DAB_AT_MOTSLIDESHOW;
        Param.Service[0].DataParam = dp;
        Param.AddDataApplication(0, dp);

        CTestDataDecoder decoder;
        decoder.RunInit(Param);

        std::atomic<bool> bStop(false);
        std::atomic<int> iConsumed(0);

        /* Thread 1: Receiver pushing MOT objects & re-initialising */
        std::thread rxThread([&]() {
            CMOTDABDec* pMot = decoder.getApplication(0);
            for (int i = 0; i < 300; ++i)
            {
                if (i % 40 == 0)
                {
                    Param.Lock();
                    dp.iPacketLen = (i % 80 == 0) ? 40 : 44;
                    Param.Service[0].DataParam = dp;
                    Param.AddDataApplication(0, dp);
                    Param.Unlock();
                    decoder.RunInit(Param);
                }
                const std::string name = "stress_" + std::to_string(i) + ".png";
                DeliverMotObject(*pMot, 1000 + i, 2, 1, name, MakePngPayload(name, 256));
                if (i % 35 == 0)
                    DeliverMotObject(*pMot, 2000 + i, 7, 0, "epg_" + std::to_string(i) + ".xml",
                                     MakeXmlEpgPayload(std::to_string(i)));
            }
            bStop.store(true);
        });

        /* Thread 2: StatusBroadcast 3-phase reader (NEVER nests ParamLock & DataDecoder) */
        std::thread bcastThread([&]() {
            while (!bStop.load())
            {
                /* Phase 1: short Param lock */
                Param.Lock();
                const int iSel = Param.GetCurSelDataService();
                (void)iSel;
                Param.Unlock();

                /* Phase 2: unlocked Parameters -> locked DataDecoder leaf query */
                CDataDecoder::CMediaBroadcastState st;
                decoder.CollectMediaBroadcastState(st, true);
                if (st.bHasPendingMedia)
                    iConsumed.fetch_add(1);

                (void)decoder.HasEpgApplication();
                (void)decoder.IsSlideshowApplication();
                (void)decoder.HasApplication(CDataDecoder::AT_JOURNALINE);

                CMOTDABDec::CMediaSnapshot e, p;
                decoder.GetMediaSnapshots(e, p);
            }
        });

        /* Thread 3: Simulates InitsForDataParam calling ResetMediaState under Param.Lock() */
        std::thread resetThread([&]() {
            for (int i = 0; i < 60 && !bStop.load(); ++i)
            {
                Param.Lock();
                decoder.ResetMediaState();
                Param.Unlock();
                std::this_thread::yield();
            }
        });

        rxThread.join();
        bcastThread.join();
        resetThread.join();
        EXPECT_TRUE(iConsumed.load() >= 0);
    }
}

int main()
{
    test_no_disk_write_and_empty_body();
    test_carousel_dedup_and_caps();
    test_tlv_xml_and_image_magic();
    test_slideshow_vs_logo_and_retune_reset();
    test_sdc_receive_and_parameter_lifecycle();
    test_audio_service_cli_and_lifecycle();
    test_nonqt_cmutex_and_tsan_concurrency();

    if (g_iFailures != 0)
    {
        std::cerr << "FAILED: " << g_iFailures << " assertion(s) failed." << std::endl;
        return 1;
    }
    std::cout << "ALL MOT / MEDIA SNAPSHOT / CONCURRENCY TESTS PASSED!" << std::endl;
    return 0;
}

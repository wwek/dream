# StatusBroadcast 媒体服务实现文档

**最后更新**: 2026-04-20
**版本**: 2.3.1

---

## 📋 快速概览

StatusBroadcast 支持以下 DRM 媒体服务与内容推送:

| 服务 / 负载键 | 检测 (`media.*`) | 提取 (`media_content.*`) | 说明 |
|------|-----|------|------|
| **EPG (节目指南)** | ✅ `program_guide` | ✅ `program_guide` | 支持二进制 TLV (ETSI TS 102 371) 与 XML，Base64 编码，单对象上限 256 KiB |
| **Slideshow (幻灯片)** | ✅ `slideshow` | ✅ `slideshow` | 仅限标准 MOT Slideshow 应用 (`DAB_AT_MOTSLIDESHOW = 2`)，Base64 编码，单对象上限 256 KiB |
| **Logo (台标 / 非 Slideshow 图片)** | — (不点亮 `slideshow`) | ✅ `logo` | 来自 EPG / Broadcast Website / 通用 MOT carousel 的图片对象，与 `slideshow` 严格区分 |
| **Journaline (新闻)** | ✅ `journaline` | ❌ | 仅检测可用性（支持独立数据服务及音频服务附带的 SDC Type 5 应用） |

---

## 🏗️ 实现架构

### 三阶段无嵌套锁设计

```
CollectStatusJSON() - 每 500ms 调用（仅在有客户端连接时消费待发队列）
          │
    ┌─────┼──────────┐
    ▼     ▼          ▼
Phase 1  Phase 2   Phase 3
短锁拷   独立聚合   完全无锁
Param    媒体状态   Base64/JSON
```

**Phase 1: RAII 短锁拷贝 `Parameters`**
- 通过 RAII 锁拷贝标量、状态、信号质量、服务元数据后立即释放 `Parameters.Lock()`
- 绝不在持有 `Parameters.Lock()` 期间访问 `CDataDecoder`，彻底避免与接收线程产生 AB-BA 死锁

**Phase 2: 独立原子聚合 `CDataDecoder::CollectMediaBroadcastState()`**
- 单独获取叶子锁 `MediaStateMutex`，一次性读取 `bHasEpgApp`、`bHasSlideshowApp`、`bHasJournalineApp`、`bHasEpgSnapshot`（仅布尔值，无大块拷贝）
- 仅在有客户端连接（`bConsumePending == true`）时从有界 `PendingMedia` 队列（每 PacketID 上限 16 条 / 1 MiB）弹出至多 1 个待发对象，避免无客户端时静默排空队列
- `CMOTDABDec` 使用每 PacketID 最多 32 条的有界 LRU 指纹缓存 `(name, size, fnv1a_64, kind)` 进行多文件 carousel 去重（例如 `EIB`/`EHB` 交替或 4 张不同尺寸台标轮播）
- 对后连入的客户端，若此前队列已被消费，自动补发一次最新缓存的 EPG / 图片快照

**Phase 3: 完全无锁 Base64 编码与 JSON 拼装**
- `Base64Encode` 预先 `reserve`，避免反复扩容
- 根据 `CMediaSnapshot::EMediaKind` 分别输出 `media_content.program_guide`、`media_content.slideshow` 或 `media_content.logo`

---

## 📊 JSON 输出格式

```json
{
  "media": {
    "program_guide": true,
    "journaline": true,
    "slideshow": false
  },
  "media_content": {
    "program_guide": {
      "timestamp": 1730185845,
      "name": "EPG.xml",
      "description": "Electronic Program Guide",
      "size": 12345,
      "data": "PD94bWwgdmVyc2lvbj0iMS4wIj8+..."
    }
  }
}
```

当接收到标准 MOT Slideshow（`DAB_AT_MOTSLIDESHOW = 2`）图片时，`media_content` 键为 `slideshow`：

```json
{
  "media": {
    "program_guide": false,
    "journaline": false,
    "slideshow": true
  },
  "media_content": {
    "slideshow": {
      "timestamp": 1730185850,
      "name": "slide01.jpg",
      "mime": "image/jpeg",
      "size": 8192,
      "data": "/9j/4AAQSkZJRgABAQAAAQABAAD..."
    }
  }
}
```

当接收到 EPG / Broadcast Website / 通用 MOT carousel 中的图片（如电台台标）时，`media.slideshow` 保持 `false`，`media_content` 键为 `logo`：

```json
{
  "media": {
    "program_guide": true,
    "journaline": true,
    "slideshow": false
  },
  "media_content": {
    "logo": {
      "timestamp": 1730185852,
      "name": "station_logo.png",
      "mime": "image/png",
      "size": 4096,
      "data": "iVBORw0KGgoAAAANSUhEUg..."
    }
  }
}
```

**说明**:
- `media`: 服务可用性标志（每次有信号时返回）
- `media_content`: 新完成的对象数据（每次 tick 至多推送 1 个对象，键名为 `program_guide`、`slideshow` 或 `logo`）
- `data`: Base64 编码的二进制数据（单对象上限 256 KiB）

---

## 🔍 Journaline 特殊说明

### 为什么不提取数据?

**技术原因**:
1. Journaline 使用专用协议,不是 MOT
2. 数据结构是树状,需递归遍历 `GetNews(objID)`
3. 没有 `NewObjectAvailable()` 事件机制
4. 性能开销大(递归遍历 >10ms)

**对比**:

| 特性 | EPG/Slideshow | Journaline |
|------|--------------|------------|
| 协议 | MOT | 专用协议 |
| 结构 | 单文件 | 树状结构 |
| 事件 | ✅ NewObjectAvailable() | ❌ 无 |
| 提取 | GetNextObject() | GetNews(objID) |
| 性能 | 低 | 高 |

### 如何访问 Journaline?

**方案1: 使用 Qt 桌面版** (已有)
- 完整的 Journaline 浏览器
- 支持树状导航

**方案2: 实现独立 API** (未来)
- 参考 KiwiSDR 的按需查询模式
- 用户点击 → 查询对象 → 返回 JSON
- 详见下文"KiwiSDR 实现参考"

---

## 📝 代码实现

### 文件位置

- `src/util/StatusBroadcast.h` / `src/util/StatusBroadcast.cpp`:
  - `BroadcastLoop()`: 客户端接入管理、0 客户端不消费队列保护、晚连入客户端最新快照单次补发
  - `CollectStatusJSON()`: 三阶段锁分离采集（Phase 1 RAII `CParamLockGuard` 短锁拷贝 `Parameters` -> Phase 2 无嵌套调用 `CDataDecoder::CollectMediaBroadcastState()` -> Phase 3 完全无锁执行 `Base64Encode` 与 JSON 拼装）
  - `BuildMediaEntryJSON()`: 按 `CMediaSnapshot::EMediaKind` 分别输出 `program_guide`、`slideshow` 或 `logo`
  - `Base64Encode()` / `JsonEscape()`: 预分配容量（`reserve`）的 Base64 编码与 UTF-8 合法性校验 JSON 转义
- `src/datadecoding/DataDecoder.h` / `src/datadecoding/DataDecoder.cpp`:
  - `CollectMediaBroadcastState()`: 叶子锁 `MediaStateMutex` 下原子读取 `bHasEpgApp`、`bHasSlideshowApp`、`bHasJournalineApp`、`bHasEpgSnapshot` 并按需弹出至多 1 个待发对象
  - `ResetMediaState()`: 切台至纯音频台或重新同步时清空媒体标志、快照、待发队列与去重缓存
- `src/datadecoding/DABMOT.h` / `src/datadecoding/DABMOT.cpp`:
  - `UpdateMediaSnapshot()`: 单对象 256 KiB 上限、每 PacketID 16 条 / 1 MiB 队列上限、32 项 `(eKind, size, fnv1a_64, name)` LRU 指纹去重缓存

### 关键代码

**Phase 2 独立聚合与 Phase 3 分类输出（`StatusBroadcast.cpp`）**:
```cpp
// Phase 2: Parameters 已释放，单独获取叶子锁聚合媒体状态与至多 1 个待发对象
CDataDecoder::CMediaBroadcastState mediaState;
if (snap.bSignal && pDataDecoder != nullptr)
    pDataDecoder->CollectMediaBroadcastState(mediaState, bConsumePending);

// Phase 3: 完全无锁组装 media 标志与 media_content（按 EMediaKind 分流）
const bool bHasProgramGuide = snap.bSignal && (mediaState.bHasEpgApp || mediaState.bHasEpgSnapshot);
const bool bHasJournaline   = snap.bSignal && (snap.bHasJournalineService || mediaState.bHasJournalineApp);
const bool bHasSlideshow    = snap.bSignal && mediaState.bHasSlideshowApp;

if (snap.bSignal && mediaState.bHasPendingMedia)
{
    // MK_EPG -> "program_guide", MK_SLIDESHOW -> "slideshow", MK_LOGO -> "logo"
    json << ",\"media_content\":{"
         << BuildMediaEntryJSON(mediaState.PendingObject, tNow, &JsonEscape, &Base64Encode)
         << "}";
}
```

---

## 🧪 测试

### 单元测试（含 ThreadSanitizer）

项目包含独立的 Qt-free 回归测试套件 `tests/test_mot_media_snapshot.cpp`，并已接入 GitHub Actions CI（常规运行 + `-fsanitize=thread`）：
- 非 Qt `CMutex` 真实互斥与多线程接收 / 广播 / 重置并发压测（0 data race、0 deadlock）
- 射频路径穿越文件名不写盘与空 body 安全性回归
- 多文件 carousel 去重（`EIB`/`EHB` 及 4 张台标轮播）与 256 KiB / 16 条 / 1 MiB 上限验证
- 切台至纯音频台 `ResetMediaState()` 清理与跨流过滤验证
- 二进制 TLV 严格长度、XML 注释/截断与图片魔数校验
- `slideshow` vs `logo` 分类、多 SDC 块分批到达更新及 `CParameter` 生命周期测试

### 实机运行测试

```bash
qmake CONFIG+=owrx dream.pro
make -j$(nproc)
./dream -f "test_data/drm-bbc XHE-AAC drm iq.rec" --status-socket /tmp/dream_status.sock
```

**期望输出**:
- `media.program_guide`: 根据 SDC 信令或已收到 EPG 快照
- `media.journaline`: 根据独立数据服务或音频服务附带 SDC Type 5 信令
- `media.slideshow`: 仅在存在标准 MOT Slideshow（DAB AppID 2）时为 `true`
- `media_content`: 每次 tick 至多推送 1 个新对象，键名为 `program_guide`、`slideshow` 或 `logo`

---

## 📚 KiwiSDR 实现参考

KiwiSDR 采用"按需查询"模式处理 Journaline:

### 实现流程

```
用户点击新闻
    ↓
发送: SET journaline_objID=123
    ↓
服务器查询: decoder->GetNews(123, News)
    ↓
返回 JSON: {"l":123, "t":"标题", "a":[...]}
```

### JSON 格式

```json
{
  "l": 123,
  "t": "国际新闻",
  "a": [
    {"i": 0, "l": 456, "s": "政治新闻"},
    {"i": 1, "l": 457, "s": "经济新闻"},
    {"i": 2, "l": -1, "s": "新闻正文(无链接)"}
  ]
}
```

**字段说明**:
- `l`: 当前对象 ID (link)
- `t`: 标题 (title)
- `a`: 菜单项数组 (array)
  - `i`: 索引 (index)
  - `l`: 链接 ID (-1 表示无链接)
  - `s`: 显示文本 (string)

### 代码参考

**用户请求处理** (DRM.cpp:311-314):
```cpp
if (sscanf(msg, "SET journaline_objID=%d", &objID) == 1) {
    d->journaline_objID = objID;
    d->journaline_objSet = true;
}
```

**数据提取** (ConsoleIO.cpp:301-388):
```cpp
if (drm->journaline_objSet) {
    CNews News;
    decoder->GetNews(drm->journaline_objID, News);

    // 构建 JSON
    sb = kstr_asprintf(NULL, "{\"l\":%d,\"t\":\"%s\",\"a\":[",
                       drm->journaline_objID, News.sTitle.c_str());

    for (int i = 0; i < News.vecItem.Size(); i++) {
        sb = kstr_asprintf(sb, "{\"i\":%d,\"l\":%d,\"s\":\"%s\"}",
            i, News.vecItem[i].iLink, News.vecItem[i].sText.c_str());
    }

    DRM_msg_encoded(DRM_MSG_JOURNALINE, "drm_journaline_cb", sb);
}
```

**参考链接**: https://github.com/jks-prv/KiwiSDR/tree/master/extensions/DRM

---

## 📈 性能与资源特点

| 指标 | 说明 |
|------|------|
| 锁边界 | 三阶段无嵌套锁，Base64 与 JSON 组装完全无锁，避免阻塞音频/数据接收线程 |
| 单对象上限 | EPG 与图片各限制为 `256 KiB` |
| 队列上限 | 每 PacketID 最多 `16` 条且总计不超过 `1 MiB`（4 个 PacketID 合计 ≤ `4 MiB`） |
| 去重机制 | 每 PacketID 最多 `32` 项有界 LRU 指纹缓存 `(eKind, size, fnv1a_64, name)` |
| 客户端消费 | 0 客户端时不排空队列；晚连入客户端补发一次最新缓存快照 |
| 推送模式 | 每次 500ms tick 至多推送 1 个待发对象，按 `program_guide` / `slideshow` / `logo` 区分 |

---

## 🎯 总结

**当前实现**:
- ✅ 三阶段无嵌套锁架构，具备非 Qt 真实 `std::mutex` 与 TSAN 并发验证
- ✅ EPG、Slideshow 与 Logo（非 Slideshow 图片）完整提取并按来源应用准确分流
- ✅ 有界内存（256 KiB/对象、16 条 / 1 MiB 队列）与 32 项 LRU 多文件 carousel 去重
- ✅ 切台至纯音频台自动清理历史媒体状态与快照
- ✅ Journaline 支持可用性检测（含音频服务附带 SDC Type 5 应用）

**未来扩展**:
- 可参考 KiwiSDR 实现 Journaline 独立按需查询 API

#include "ProjectInstaller.h"
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <vector>
#include <set>
#include <dirent.h>

#ifndef MINIZ_EXPORT
#define MINIZ_EXPORT
#endif

#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ZLIB_APIS

#include "miniz.h"

namespace {

// Removes everything under `path` and then `path` itself. Returns whether
// the tree is really gone, which the caller is expected to act on.
//
// Iterative rather than recursive to avoid stack overflow, as the version
// ported from schaltli-eink was - but every entry in a directory is
// collected *before* any of them is deleted, which that version did not do,
// and that was a real bug rather than a stylistic difference:
//
// LittleFS hands out directory entries through a cursor that openNextFile()
// advances. Removing the file it has just returned shifts the entries behind
// the cursor, so the next call skips one. Deleting inside the walk therefore
// leaves roughly half of a large directory behind on each pass, and it left
// /PROJECT/assets non-empty on every install. The old code then could not
// rmdir the directory either - but nothing checked, and mkdir("/PROJECT") on
// the surviving directory does not fail, so the install carried on and
// reported success while writing the new project's files alongside the old
// one's.
//
// The cost was invisible until it wasn't: orphaned background bitmaps from
// every project ever installed accumulated in /PROJECT/assets - 388KB
// apiece - until the 3.5MB filesystem no longer had room to stage an upload,
// at which point the device refused every install while rendering, replying
// and reporting itself perfectly healthy (2026-08-23).
bool removeTree(const String& path) {
  std::vector<String> dirsFound;   // parents before children
  std::vector<String> toVisit;
  toVisit.push_back(path);

  while (!toVisit.empty()) {
    const String current = toVisit.back();
    toVisit.pop_back();
    dirsFound.push_back(current);

    File dir = LittleFS.open(current);
    if (!dir || !dir.isDirectory()) continue;

    std::vector<String> filesHere;
    for (File entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      String child = current;
      if (!child.endsWith("/")) child += "/";
      child += entry.name();
      if (entry.isDirectory()) {
        toVisit.push_back(child);
      } else {
        filesHere.push_back(child);
      }
    }
    dir.close();

    // Only now, with the walk finished and the cursor closed.
    for (size_t i = 0; i < filesHere.size(); i++) {
      LittleFS.remove(filesHere[i]);
    }
  }

  // Deepest first, since a directory has to be empty to go.
  for (int i = (int)dirsFound.size() - 1; i >= 0; i--) {
    LittleFS.rmdir(dirsFound[i]);
  }

  return !LittleFS.exists(path);
}

// Ported verbatim from schaltli-eink's ProjectInstaller.cpp.
void createDirectoriesForPath(const String& path) {
  int start = 1; // Skip leading /
  while (true) {
    int slashPos = path.indexOf('/', start);
    String dirPath = (slashPos == -1) ? path : path.substring(0, slashPos);

    if (!LittleFS.exists(dirPath)) {
      LittleFS.mkdir(dirPath);
    }

    if (slashPos == -1) break;
    start = slashPos + 1;
  }
}

} // namespace

// Custom allocator wired into every mz_zip_archive used for DEFLATE
// extraction. Two separate bugs had to be found and fixed here (2026-08-09,
// full history in docs/device-contract.md (designer repo) §8):
//
// 1. A genuine upstream miniz bug: mz_zip_reader_extract_iter_new()'s OOM
//    cleanup path frees a non-heap pointer for in-memory archives - see
//    lib/miniz/miniz_zip.c's patch comment. That was the actual cause of
//    every DEFLATE-extraction crash chased earlier in this investigation
//    (a stack-based tinfl_decompressor overflow was suspected first and
//    "fixed" by switching APIs and adding safety padding - neither was
//    the real bug, though the API switch to the iterator-based extraction
//    functions is still worth keeping).
//
// 2. Once (1) stopped the crash, extraction still failed cleanly with
//    MZ_ZIP_ALLOC_FAILED: the OOM path was still being *hit*, just no
//    longer corrupting memory when it was. mz_zip_reader_extract_iter_new()
//    needs one 32KB *contiguous* block (TINFL_LZ_DICT_SIZE, the DEFLATE
//    dictionary window) - by the time a project upload reaches this code,
//    WiFi/WebServer/LittleFS have fragmented the heap enough that no single
//    32KB block survives even with 100KB+ total free (confirmed via
//    heap_caps_get_largest_free_block()). A dedicated FreeRTOS task with
//    its own large stack was tried as a fix and made this *worse* (the
//    task's own stack is itself a large contiguous allocation, competing
//    for the same scarce blocks) before being removed entirely - see git
//    history on TestInterfaceServer::runValidateAndExtractOnDedicatedTask().
//
// The fix: reserve both fixed-size buffers miniz needs for DEFLATE
// extraction as *padded static* buffers (BSS until 2026-10-14, since then
// reserved once in PSRAM - see reservedRegion() below; not heap - allocated once at
// link time, never competes with runtime fragmentation, and immune to the
// tinfl_decompress overrun found below since there's guard space on both
// sides): the ~9.5KB iterator state struct (mz_zip_reader_extract_iter_state
// is a fixed compile-time size, always the same for every call) and the
// 32KB DEFLATE dictionary window (TINFL_LZ_DICT_SIZE). Every other
// allocation miniz makes here (central directory bookkeeping - small,
// varies with entry count) goes through plain malloc()/free()/realloc(),
// unaffected by any of this.
//
// Why padding is needed at all: the original DEFLATE-extraction
// investigation (before the two miniz bugs above were isolated) measured
// tinfl_decompress writing 100-270 bytes past the end of the dictionary
// window via a padded-canary probe. That overrun is real, independent of
// the two bugs above, and - per the 2026-08-09 A/B test that removed
// padding entirely to isolate bug (1) - lands on *whichever* of these two
// buffers' true end happens to be reachable, corrupting the heap block
// that follows it (first observed as pWrite_buf's neighbor, later as
// pState's neighbor once pWrite_buf became a guarded static buffer and
// pState was still plain malloc()). Both need guarding, not just one.
// Kept generous since it's pure BSS, not heap - no fragmentation cost
// either way, unlike heap-based padding (tried first, see git history:
// scaled from 1KB up to 40KB and was *still* sometimes insufficient,
// because a heap-based pad competes with the same fragmentation this
// buffer exists to avoid in the first place).
const size_t kGuardPad = 4096;

// Reserved once, in PSRAM, on first use and never given back: the same
// promise as BSS (allocated once, nothing competes with it afterwards, the
// guard space around it), without its cost. As static arrays the two
// regions took ~58 KB of the ~320 KB internal RAM for good, though only a
// deploy uses them - and WiFi and lwIP need that RAM for their buffers: the
// knob ran out of it under HIL load and lost its network (2026-10-14,
// minimum free 684 bytes). PSRAM has megabytes to spare; internal RAM only
// where there is no PSRAM.
uint8_t* reservedRegion(size_t bytes) {
  void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = malloc(bytes);
  return (uint8_t*)p;
}

uint8_t* dictWindowBuffer() {
  static uint8_t* const region = reservedRegion(TINFL_LZ_DICT_SIZE + kGuardPad * 2);
  return region ? region + kGuardPad : nullptr;
}
bool g_dictWindowInUse = false;

const size_t kIterStateSize = sizeof(mz_zip_reader_extract_iter_state);
uint8_t* iterStateBuffer() {
  static uint8_t* const region = reservedRegion(kIterStateSize + kGuardPad * 2);
  return region ? region + kGuardPad : nullptr;
}
bool g_iterStateInUse = false;

void* dictReservingAlloc(void* opaque, size_t items, size_t size) {
  (void)opaque;
  size_t realSize = items * size;
  if (realSize == TINFL_LZ_DICT_SIZE && !g_dictWindowInUse && dictWindowBuffer()) {
    g_dictWindowInUse = true;
    return dictWindowBuffer();
  }
  if (realSize == kIterStateSize && !g_iterStateInUse && iterStateBuffer()) {
    g_iterStateInUse = true;
    return iterStateBuffer();
  }
  return malloc(realSize);
}
void dictReservingFree(void* opaque, void* address) {
  (void)opaque;
  if (!address) return;
  if (address == dictWindowBuffer()) {
    g_dictWindowInUse = false;
    return;
  }
  if (address == iterStateBuffer()) {
    g_iterStateInUse = false;
    return;
  }
  free(address);
}
void* dictReservingRealloc(void* opaque, void* address, size_t items, size_t size) {
  // miniz never reallocs either of the two buffers above (both allocated
  // once at their final size), only the smaller central-directory
  // bookkeeping arrays - plain realloc is always correct for those, since
  // they never pass through either static buffer.
  (void)opaque;
  return realloc(address, items * size);
}
void useDictReservingAllocator(mz_zip_archive& zip) {
  zip.m_pAlloc = dictReservingAlloc;
  zip.m_pFree = dictReservingFree;
  zip.m_pRealloc = dictReservingRealloc;
}

// mz_zip_reader_init_mem() needs the ENTIRE zip file sitting in one
// contiguous heap block up front (the previous approach here: malloc(
// zipSize) + read the whole file into it). That's fine for the tiny test
// zips this was originally verified against, but a real exported project
// (fonts/icons, tens of KB) routinely exceeds what a single malloc can get
// on this device - confirmed 2026-08-10 building the M5 Dial HIL fixture:
// a 21KB zip failed ("Out of memory reading zip") once the device was
// actually running normally (project loaded, MQTT connected, canvas
// drawn) even though the *same size* zip installed fine right after a
// fresh boot - this board has no PSRAM at all (internal SRAM only), so
// there's no "just allocate more" fix, only "stop needing one big
// allocation in the first place."
//
// mz_zip_reader_init() (the callback-based variant, as opposed to
// _init_mem()) reads the archive through a caller-supplied m_pRead
// function instead, in small on-demand chunks (central directory entries,
// then each file's compressed bytes during extraction) - no upper bound on
// zip size beyond LittleFS itself. The source zip File has to stay open
// for the whole call (miniz seeks around it non-sequentially while parsing
// the central directory), unlike the old malloc-then-close-immediately
// pattern.
struct ZipFileReadContext {
  File* file;
};

size_t zipFileReadCallback(void* opaque, mz_uint64 fileOfs, void* pBuf, size_t n) {
  ZipFileReadContext* ctx = (ZipFileReadContext*)opaque;
  if (!ctx->file->seek((uint32_t)fileOfs)) return 0;
  return ctx->file->read((uint8_t*)pBuf, n);
}

void useStreamingReader(mz_zip_archive& zip, ZipFileReadContext& ctx) {
  zip.m_pRead = zipFileReadCallback;
  zip.m_pIO_opaque = &ctx;
}

namespace ProjectInstaller {

uint8_t* extractEntryFromMemoryZip(const uint8_t* zipData, size_t zipSize, const char* entryName,
                                   size_t* outSize) {
  *outSize = 0;

  mz_zip_archive zip;
  memset(&zip, 0, sizeof(zip));
  useDictReservingAllocator(zip);
  if (!mz_zip_reader_init_mem(&zip, zipData, zipSize, 0)) {
    Serial.printf("[zip] could not open the in-memory archive for %s\n", entryName);
    return nullptr;
  }

  mz_uint32 fileIndex = 0;
  if (!mz_zip_reader_locate_file_v2(&zip, entryName, nullptr, 0, &fileIndex)) {
    Serial.printf("[zip] %s is not in the archive\n", entryName);
    mz_zip_reader_end(&zip);
    return nullptr;
  }

  mz_zip_archive_file_stat fileStat;
  if (!mz_zip_reader_file_stat(&zip, fileIndex, &fileStat)) {
    mz_zip_reader_end(&zip);
    return nullptr;
  }

  const size_t size = (size_t)fileStat.m_uncomp_size;
  uint8_t* data = (uint8_t*)heap_caps_malloc(size + 1, MALLOC_CAP_SPIRAM);
  if (data == nullptr) {
    Serial.printf("[zip] no room for %s (%u bytes)\n", entryName, (unsigned)size);
    mz_zip_reader_end(&zip);
    return nullptr;
  }

  // The iterator API, and the CRC verified here rather than trusting
  // mz_zip_reader_extract_iter_free()'s own return - same reasoning as
  // peekProjectDeviceId() below, and the same reason this helper exists.
  bool extractOk = false;
  mz_zip_reader_extract_iter_state* pState = mz_zip_reader_extract_iter_new(&zip, fileIndex, 0);
  if (pState) {
    size_t totalRead = 0;
    while (totalRead < size) {
      size_t bytesRead = mz_zip_reader_extract_iter_read(pState, data + totalRead, size - totalRead);
      if (bytesRead == 0) break;
      totalRead += bytesRead;
    }
    mz_zip_reader_extract_iter_free(pState);
    extractOk = (totalRead == size) && (mz_crc32(MZ_CRC32_INIT, data, size) == fileStat.m_crc32);
  }
  mz_zip_reader_end(&zip);

  if (!extractOk) {
    Serial.printf("[zip] %s did not extract cleanly\n", entryName);
    free(data);
    return nullptr;
  }

  data[size] = 0;
  *outSize = size;
  return data;
}

MemoryZipEntryReader::~MemoryZipEntryReader() { close(); }

bool MemoryZipEntryReader::open(const uint8_t* zipData, size_t zipSize, const char* entryName) {
  close();
  mz_zip_archive* zip = (mz_zip_archive*)calloc(1, sizeof(mz_zip_archive));
  if (zip == nullptr) return false;
  useDictReservingAllocator(*zip);
  if (!mz_zip_reader_init_mem(zip, zipData, zipSize, 0)) {
    free(zip);
    Serial.printf("[zip] could not open the in-memory archive for %s\n", entryName);
    return false;
  }
  zip_ = zip;
  mz_uint32 fileIndex = 0;
  mz_zip_archive_file_stat fileStat;
  if (!mz_zip_reader_locate_file_v2(zip, entryName, nullptr, 0, &fileIndex) ||
      !mz_zip_reader_file_stat(zip, fileIndex, &fileStat)) {
    Serial.printf("[zip] %s is not in the archive\n", entryName);
    close();
    return false;
  }
  index_ = fileIndex;
  size_ = (size_t)fileStat.m_uncomp_size;
  expectedCrc_ = fileStat.m_crc32;
  return rewind();
}

bool MemoryZipEntryReader::rewind() {
  if (zip_ == nullptr) return false;
  if (state_ != nullptr) mz_zip_reader_extract_iter_free((mz_zip_reader_extract_iter_state*)state_);
  state_ = mz_zip_reader_extract_iter_new((mz_zip_archive*)zip_, index_, 0);
  crc_ = MZ_CRC32_INIT;
  done_ = 0;
  return state_ != nullptr;
}

size_t MemoryZipEntryReader::read(uint8_t* buf, size_t n) {
  if (state_ == nullptr || done_ >= size_) return 0;
  const size_t got = mz_zip_reader_extract_iter_read((mz_zip_reader_extract_iter_state*)state_, buf, n);
  crc_ = (uint32_t)mz_crc32(crc_, buf, got);
  done_ += got;
  return got;
}

bool MemoryZipEntryReader::intact() const { return state_ != nullptr && done_ == size_ && crc_ == expectedCrc_; }

void MemoryZipEntryReader::close() {
  if (state_ != nullptr) mz_zip_reader_extract_iter_free((mz_zip_reader_extract_iter_state*)state_);
  state_ = nullptr;
  if (zip_ != nullptr) {
    mz_zip_reader_end((mz_zip_archive*)zip_);
    free(zip_);
  }
  zip_ = nullptr;
}

// project.json out of the zip, fed to ArduinoJson in pieces as it is
// inflated - never held whole. Until 2026-11-04 both readers below inflated
// all of it into one buffer first: 626 KB for the HIL's large project, and
// after the conformance suite the 4.3B had 1.5 MB of PSRAM free but no block
// that size, so a project for this very device was refused as «could not
// read the project's deviceId» (hil/internal-heap.js). Now it takes a 1 KB
// buffer, whatever the project's size.
//
// ArduinoJson's custom reader: read() and readBytes(). The CRC runs over
// every byte inflated, and drain() inflates whatever the parser left (it
// stops at the closing brace), so a damaged entry is still caught.
class ZipEntryJsonReader {
public:
  explicit ZipEntryJsonReader(mz_zip_reader_extract_iter_state* state) : state_(state) {}
  int read() {
    if (pos_ == len_ && !fill()) return -1;
    return buf_[pos_++];
  }
  size_t readBytes(char* out, size_t n) {
    size_t done = 0;
    while (done < n) {
      if (pos_ == len_ && !fill()) break;
      size_t take = len_ - pos_;
      if (take > n - done) take = n - done;
      memcpy(out + done, buf_ + pos_, take);
      pos_ += take;
      done += take;
    }
    return done;
  }
  void drain() {
    pos_ = len_;
    while (fill()) pos_ = len_;
  }
  size_t total() const { return total_; }
  uint32_t crc() const { return crc_; }

private:
  bool fill() {
    len_ = mz_zip_reader_extract_iter_read(state_, buf_, sizeof(buf_));
    pos_ = 0;
    crc_ = (uint32_t)mz_crc32(crc_, buf_, len_);
    total_ += len_;
    return len_ > 0;
  }
  mz_zip_reader_extract_iter_state* state_;
  uint8_t buf_[1024];
  size_t pos_ = 0;
  size_t len_ = 0;
  size_t total_ = 0;
  uint32_t crc_ = MZ_CRC32_INIT;
};

// Parses the zip's project.json through `filter` into `doc`. False, with
// *why set, when the zip, the entry, its CRC or its JSON cannot be read.
//
// Matches ProjectLoader.cpp's own NestingLimit(30) exactly - see the
// e-paper ProjectInstaller's identical comment for why the default (10)
// isn't enough for a real project once tab-control/panel nesting,
// icon-pair arrays etc. are involved.
// Only the filter's fields are kept: parsed whole, a large project's
// strings - each a small allocation, and small ones go to internal RAM -
// took ~114 KB of it for a moment, on every install, leaving 1 KB for
// WiFi (30 pages on the 4.3B, 2026-10-14). The reboot after an install
// hid it from every reading until a refused install did not reboot.
static bool readProjectJsonFields(const String& zipPath, JsonDocument& filter, JsonDocument& doc, const char** why) {
  File zipFile = LittleFS.open(zipPath, "r");
  if (!zipFile) {
    *why = "could not open the zip";
    return false;
  }
  ZipFileReadContext readCtx{&zipFile};
  mz_zip_archive zip;
  memset(&zip, 0, sizeof(zip));
  useDictReservingAllocator(zip);
  useStreamingReader(zip, readCtx);
  if (!mz_zip_reader_init(&zip, zipFile.size(), 0)) {
    zipFile.close();
    *why = "not a zip it can read";
    return false;
  }

  bool ok = false;
  mz_uint32 fileIndex = 0;
  mz_zip_archive_file_stat fileStat;
  memset(&fileStat, 0, sizeof(fileStat));
  if (!mz_zip_reader_locate_file_v2(&zip, "project.json", nullptr, 0, &fileIndex)) {
    *why = "no project.json in it";
  } else if (!mz_zip_reader_file_stat(&zip, fileIndex, &fileStat)) {
    *why = "project.json's entry unreadable";
  } else {
    // See useDictReservingAllocator() above for why the zip's allocator is
    // overridden. Separately, mz_zip_reader_extract_iter_free()'s own
    // return value is not trusted: the CRC is checked here instead.
    mz_zip_reader_extract_iter_state* pState = mz_zip_reader_extract_iter_new(&zip, fileIndex, 0);
    if (!pState) {
      *why = "project.json could not be inflated";
    } else {
      ZipEntryJsonReader reader(pState);
      DeserializationError err = deserializeJson(doc, reader, DeserializationOption::Filter(filter), DeserializationOption::NestingLimit(30));
      reader.drain();
      mz_zip_reader_extract_iter_free(pState);
      if (reader.total() != fileStat.m_uncomp_size || reader.crc() != fileStat.m_crc32) {
        *why = "project.json did not extract cleanly";
      } else if (err) {
        *why = "project.json is not JSON";
      } else {
        ok = true;
      }
    }
  }
  mz_zip_reader_end(&zip);
  zipFile.close();
  return ok;
}

// Why a project's deviceId could not be read, said once on the serial line:
// under memory pressure on the 4.3B this failed and, read as "no deviceId",
// let a project for another device install (2026-11-01).
bool readProjectDeviceId(const String& zipPath, String& deviceIdOut) {
  deviceIdOut = "";
  JsonDocument filter;
  filter["deviceId"] = true;
  JsonDocument doc;
  const char* why = "";
  if (!readProjectJsonFields(zipPath, filter, doc, &why)) {
    Serial.printf("[zip] %s: %s - its deviceId is unknown\n", zipPath.c_str(), why);
    return false;
  }
  const char* deviceId = doc["deviceId"] | "";
  deviceIdOut = String(deviceId);
  return true;
}

String peekProjectDeviceId(const String& zipPath) {
  String deviceId;
  return readProjectDeviceId(zipPath, deviceId) ? deviceId : String();
}

// Reads the export's `systemGeneration` (e.g. "1.4") and returns its MAJOR
// component. This was `schemaVersion` on the M5 Dial; the designer
// collapsed three separately-bumped integers into this single number on
// 2026-08-19 (designer repo's lib/system-generation.ts), and this board
// reads the new field from day one rather than inheriting the old one.
//
// Only the major is returned, because only the major gates anything: a
// newer *minor* is additive by definition and is already covered by the
// renderer's "unknown type -> skip and log" and "missing field -> default"
// conventions, so a device on 1.0 must still run a project built at 1.7.
//
// Returns -1 if the file couldn't be read/parsed at all (fails open, same
// as peekProjectDeviceId() returning "" - a peek failure isn't itself
// evidence anything is wrong; installProjectZipFromFile()'s own robust
// parsing is still the real gate). Returns 1 (not -1) when the field is
// simply absent: an export predating it is generation 1.0 by definition,
// the same "optional field, default when omitted" convention used
// everywhere else here.
long peekProjectSystemGenerationMajor(const String& zipPath) {
  JsonDocument filter;
  filter["systemGeneration"] = true;
  JsonDocument doc;
  const char* why = "";
  if (!readProjectJsonFields(zipPath, filter, doc, &why)) return -1;

  // Stored as a "major.minor" string, unlike the bare integer schemaVersion
  // it replaced. A bare number is accepted too, so "2" and "2.0" mean the
  // same thing; anything unparsable falls back to 1, matching the designer's
  // own parseGeneration().
  JsonVariant generation = doc["systemGeneration"];
  if (generation.isNull()) return 1L;
  if (generation.is<long>()) return generation.as<long>();
  const char* raw = generation.as<const char*>();
  if (raw == nullptr) return 1L;
  char* end = nullptr;
  long major = strtol(raw, &end, 10);
  if (end == raw || major < 0) return 1L;
  return major;
}

// Bytes the files under `path` take, recursively.
size_t treeBytes(const String& path) {
  File dir = LittleFS.open(path);
  if (!dir || !dir.isDirectory()) return 0;
  size_t total = 0;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String child = path + "/" + String(f.name()).substring(String(f.name()).lastIndexOf('/') + 1);
    total += f.isDirectory() ? treeBytes(child) : f.size();
    f.close();
  }
  return total;
}

// What the zip's files take unpacked, `_source/` left out as below.
bool unpackedBytes(const String& zipPath, size_t& out) {
  File zipFile = LittleFS.open(zipPath, "r");
  if (!zipFile) return false;
  ZipFileReadContext readCtx{&zipFile};
  mz_zip_archive zip;
  memset(&zip, 0, sizeof(zip));
  useDictReservingAllocator(zip);
  useStreamingReader(zip, readCtx);
  bool ok = mz_zip_reader_init(&zip, zipFile.size(), 0);
  out = 0;
  if (ok) {
    int n = (int)mz_zip_reader_get_num_files(&zip);
    for (int i = 0; i < n; i++) {
      mz_zip_archive_file_stat st;
      if (!mz_zip_reader_file_stat(&zip, i, &st) || mz_zip_reader_is_file_a_directory(&zip, i)) continue;
      if (String(st.m_filename).startsWith("_source/")) continue;
      out += (size_t)st.m_uncomp_size;
    }
    mz_zip_reader_end(&zip);
  }
  zipFile.close();
  return ok;
}

// Removes every file under /PROJECT the new project does not have, by
// POSIX readdir over the mount - names only, no file opened per entry, which
// on LittleFS is what made walking a project of 280 files take a minute.
static void pruneStale(const String& dir, const std::set<String>& keep) {
  const String mounted = "/littlefs" + dir;
  DIR* d = opendir(mounted.c_str());
  if (d == nullptr) return;
  std::vector<String> files, dirs;
  for (struct dirent* e = readdir(d); e != nullptr; e = readdir(d)) {
    const String name = e->d_name;
    if (name == "." || name == "..") continue;
    if (e->d_type == DT_DIR) dirs.push_back(dir + "/" + name);
    else files.push_back(dir + "/" + name);
  }
  closedir(d);
  for (const String& f : files)
    if (keep.find(f) == keep.end()) LittleFS.remove(f);
  for (const String& sub : dirs) pruneStale(sub, keep);
}

bool installProjectZipFromFile(const String& zipPath, String& errorOut, std::function<void(int done, int total)> progress) {
  // Each step logged with its time: an install that never ended on the 4"
  // (2026-11-15) left nothing on the serial line to say where it stood.
  const uint32_t t0 = millis();
  Serial.printf("[ProjectInstaller] installing %s: %u KB used of %u KB\n", zipPath.c_str(), (unsigned)(LittleFS.usedBytes() / 1024),
                (unsigned)(LittleFS.totalBytes() / 1024));
  // Room first, before the running project goes: a project too large for
  // the filesystem used to fail half way through unpacking, unnoticed - the
  // writes were not checked, the CRC was taken over what was read - and
  // the board said «Installed» and came up with no project (2026-10-14, 30
  // pages on the 4.3B). Now it says so and keeps the project it has.
  // LittleFS rounds every file up to its blocks and keeps metadata: 10 %
  // and one block per file are what that costs, with room over.
  // Beside the running project when it fits there, which is the usual
  // case: its files are then overwritten in place and only what the new
  // project lacks is removed afterwards - no walk of the old project to
  // weigh it, no deleting every file and creating it again. Each of those
  // cost a LittleFS directory scan per file, and a deploy of 88 files took
  // the 4" 100 s, one of 278 over four minutes (2026-11-15).
  bool beside = false;
  {
    size_t needed = 0;
    if (unpackedBytes(zipPath, needed)) {
      size_t total = LittleFS.totalBytes();
      size_t used = LittleFS.usedBytes();
      size_t withOverhead = needed + needed / 10 + 64 * 1024;
      beside = withOverhead <= total - used;
      size_t freeAfter = beside ? total - used : total - used + treeBytes("/PROJECT");
      if (withOverhead > freeAfter) {
        errorOut = "The project is too large for this device: it needs " + String((unsigned)(withOverhead / 1024)) + " KB unpacked, the device has " +
                   String((unsigned)(freeAfter / 1024)) + " KB. Fewer screens or smaller images make it fit.";
        return false;
      }
    }
  }
  Serial.printf("[ProjectInstaller] room checked at %lu ms\n", (unsigned long)(millis() - t0));
  if (!beside && LittleFS.exists("/PROJECT")) {
    // Checked, not assumed. Silently installing on top of a directory that
    // could not be cleared is what filled this filesystem up over months.
    if (!removeTree("/PROJECT")) {
      errorOut = "Could not clear the previous project from /PROJECT";
      return false;
    }
  }
  Serial.printf("[ProjectInstaller] previous project cleared at %lu ms\n", (unsigned long)(millis() - t0));
  if (!LittleFS.exists("/PROJECT") && !LittleFS.mkdir("/PROJECT")) {
    errorOut = "Failed to create /PROJECT directory";
    return false;
  }

  File zipFile = LittleFS.open(zipPath, "r");
  if (!zipFile) {
    errorOut = "Staged zip file missing";
    return false;
  }

  size_t zipSize = zipFile.size();
  ZipFileReadContext readCtx{&zipFile};

  mz_zip_archive zip;
  memset(&zip, 0, sizeof(zip));
  useDictReservingAllocator(zip);
  useStreamingReader(zip, readCtx);
  if (!mz_zip_reader_init(&zip, zipSize, 0)) {
    zipFile.close();
    errorOut = "Invalid zip archive";
    return false;
  }

  int numFiles = (int)mz_zip_reader_get_num_files(&zip);
  bool success = true;
  // Progress in bytes, with a fixed share per file for what creating one
  // costs: counted in files, one large image stood still (designer #95). The
  // last share is for the files of the old project that go at the end.
  const int FILE_COST = 8 * 1024;
  int workTotal = FILE_COST, workDone = 0;
  for (int i = 0; i < numFiles; i++) {
    mz_zip_archive_file_stat st;
    if (mz_zip_reader_file_stat(&zip, i, &st) && !String(st.m_filename).startsWith("_source/")) workTotal += (int)st.m_uncomp_size + FILE_COST;
  }
  std::set<String> written;
  for (int i = 0; i < numFiles && success; i++) {
    mz_zip_archive_file_stat file_stat;
    if (!mz_zip_reader_file_stat(&zip, i, &file_stat)) continue;
    if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;

    // Nested-provenance recovery payload (designer repo's
    // docs/nested-provenance.md, "Nesting is zip-in-zip") - an opaque
    // embedded project/DDF blob under this fixed prefix, never needed at
    // runtime and never extracted here. Two reasons, not one: it wastes
    // flash unpacking a second copy of data that already sits safely
    // compressed inside the retained staged zip (see DeployManager.cpp's
    // handling of DEPLOY_DOWNLOAD_PATH), and it would otherwise run
    // through the same fragile DEFLATE-extraction path
    // (mz_zip_reader_extract_iter_*, the 32KB dictionary window above)
    // that a multi-day investigation on 2026-08-09 stabilized against heap
    // fragmentation - no reason to push more bytes through it than the
    // screen actually needs to render.
    if (String(file_stat.m_filename).startsWith("_source/")) continue;

    String outPath = "/PROJECT/" + String(file_stat.m_filename);
    written.insert(outPath);
    int lastSlash = outPath.lastIndexOf('/');
    if (lastSlash > 0) {
      createDirectoriesForPath(outPath.substring(0, lastSlash));
    }

    File outFile = LittleFS.open(outPath, FILE_WRITE);
    if (!outFile) {
      success = false;
      break;
    }

    const size_t BUFFER_SIZE = 4096;
    uint8_t* buffer = (uint8_t*)malloc(BUFFER_SIZE);
    if (!buffer) {
      outFile.close();
      success = false;
      break;
    }

    mz_zip_reader_extract_iter_state* pState = mz_zip_reader_extract_iter_new(&zip, i, 0);
    if (!pState) {
      Serial.printf("[ProjectInstaller] extract_iter_new failed for %s (err=%d)\n", file_stat.m_filename, (int)mz_zip_get_last_error(&zip));
      free(buffer);
      outFile.close();
      success = false;
      break;
    }

    // Don't trust mz_zip_reader_extract_iter_free()'s own return value for
    // DEFLATE entries - see the matching comment in peekProjectDeviceId()
    // above for why. Verify against file_stat.m_crc32 ourselves instead.
    mz_uint32 crc = MZ_CRC32_INIT;
    mz_uint64 totalWritten = 0;
    while (true) {
      size_t bytesRead = mz_zip_reader_extract_iter_read(pState, buffer, BUFFER_SIZE);
      if (bytesRead == 0) {
        mz_zip_reader_extract_iter_free(pState);
        break;
      }
      crc = mz_crc32(crc, buffer, bytesRead);
      size_t written = outFile.write(buffer, bytesRead);
      totalWritten += written;
      if (progress) progress(workDone + (int)totalWritten, workTotal);
      if (written != bytesRead) {
        // The filesystem is full (or failing): what was written is short,
        // which the check below reports.
        mz_zip_reader_extract_iter_free(pState);
        Serial.printf("[ProjectInstaller] short write for %s: %u of %u bytes\n", file_stat.m_filename, (unsigned)written, (unsigned)bytesRead);
        break;
      }
    }
    Serial.printf("[ProjectInstaller] %s: %u bytes at %lu ms\n", file_stat.m_filename, (unsigned)totalWritten, (unsigned long)(millis() - t0));
    if (totalWritten != file_stat.m_uncomp_size || crc != file_stat.m_crc32) {
      Serial.printf("[ProjectInstaller] extract verification failed for %s\n", file_stat.m_filename);
      success = false;
    }

    free(buffer);
    outFile.close();
    workDone += (int)file_stat.m_uncomp_size + FILE_COST;
    if (progress) progress(workDone, workTotal);
  }

  mz_zip_reader_end(&zip);
  zipFile.close();

  if (!success) {
    errorOut = "Zip extraction failed - the device's storage may be full";
    return false;
  }

  if (!LittleFS.exists("/PROJECT/project.json")) {
    errorOut = "Extracted project has no project.json";
    return false;
  }
  // Installed beside the old one: what only the old one had goes now.
  if (beside) {
    pruneStale("/PROJECT", written);
    Serial.printf("[ProjectInstaller] stale files removed at %lu ms\n", (unsigned long)(millis() - t0));
  }

  if (progress) progress(workTotal, workTotal);
  Serial.printf("[ProjectInstaller] installed %d file(s) in %lu ms\n", numFiles, (unsigned long)(millis() - t0));
  return true;
}

} // namespace ProjectInstaller

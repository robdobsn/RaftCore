/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// FileSystem
// Handles SPIFFS/LittleFS and SD card file access
//
// Rob Dobson 2018-2020
//
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#pragma once

#include <list>
#include <vector>
#include <atomic>
#include <string>
#include "RaftUtils.h"
#include "RaftThreading.h"
#include "FileStreamBlock.h"
#include "SpiramAwareAllocator.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

class FileSystem
{
public:
    FileSystem();
    virtual ~FileSystem();

    // Local file system types
    typedef enum {
        LOCAL_FS_DISABLE,
        LOCAL_FS_SPIFFS,
        LOCAL_FS_LITTLEFS,
    } LocalFileSystemType;

    // Setup 
    void setup(LocalFileSystemType localFsType, bool localFsFormatIfCorrupt, bool enableSD, 
        int sdMOSIPin, int sdMISOPin, int sdCLKPin, int sdCSPin, bool defaultToSDIfAvailable,
        bool cacheFileSystemInfo, bool sdScanUsedAtBoot);

    // SD card SPI clock in kHz (call before setup; default 20000 - the ESP-IDF default). Boards with long or
    // unterminated SD lines, or no pull-ups, may need less; 400 is the slowest a card accepts and is useful
    // when bringing up new hardware
    void setSDFreqKHz(uint32_t sdFreqKHz) { _sdFreqKHz = sdFreqKHz; }

    // Service
    void loop();

    // Reformat
    bool reformat(const String& fileSystemStr, String& respStr, bool force);

    // Get path of root of default file system
    String getDefaultFSRoot() const;

    // Get a list of files on the file system as a JSON format string
    // {"rslt":"ok","diskSize":123456,"diskUsed":1234,"folder":"/","files":[{"name":"file1.txt","size":223},{"name":"file2.txt","size":234}]}
    bool getFilesJSON(const char* req, const String& fileSystemStr, const String& folderStr, String& respStr);

    // Get file contents as a string
    // If a non-null pointer is returned then it must be freed by caller
    uint8_t* getFileContents(const String& fileSystemStr, const String& filename, int maxLen=0);

    // Set file contents from string
    bool setFileContents(const String& fileSystemStr, const String& filename, String& fileContents);

    // Delete file on file system
    bool deleteFile(const String& fileSystemStr, const String& filename);

    // Rename a file on a file system, replacing one with the new name (atomically on LittleFS)
    bool renameFile(const String& fileSystemStr, const String& fromName, const String& toName);
    
    // Test file exists and get info
    bool getFileInfo(const String& fileSystemStr, const String& filename, uint32_t& fileLength);

    // Get file name extension
    static String getFileExtension(const String& filename);

    // Read line from file
    char* readLineFromFile(char* pBuf, int maxLen, FILE* pFile);

    // Read line from file
    String readLineFromFile(FILE* pFile, int maxLen);

    // Exists - check if file exists
    bool exists(const char* path) const;

    // Stat (details on a file)
    typedef enum {
        FILE_SYSTEM_STAT_NO_EXIST,
        FILE_SYSTEM_STAT_DIR,
        FILE_SYSTEM_STAT_FILE,
    } FileSystemStatType;

    // Get stat
    FileSystemStatType pathType(const char* filename);

    // Get a file path using default file system if necessary
    bool getFileFullPath(const String& filename, String& fileFullPath) const;

    // Get a section of a file
    bool getFileSection(const String& fileSystemStr, const String& filename, uint32_t sectionStart, uint8_t* pBuf, 
            uint32_t sectionLen, uint32_t& readLen);

    /////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    /// @brief Get a section of a file
    /// @param fileSystemStr File system string
    /// @param filename Filename
    /// @param sectionStart Start position in file
    /// @param sectionLen Length of section to read
    /// @return true if successful
    SpiramAwareUint8Vector getFileSection(const String& fileSystemStr, const String& filename, uint32_t sectionStart,
                uint32_t sectionLen);

    // Get a line from a text file
    bool getFileLine(const String& fileSystemStr, const String& filename, uint32_t startFilePos, uint8_t* pBuf, 
            uint32_t lineMaxLen, uint32_t& fileCurPos);

    /////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    /// @brief Get a line from a text file
    /// @param fileSystemStr File system string
    /// @param filename Filename
    /// @param startFilePos Start position in file
    /// @param pBuf Buffer to read into
    /// @param lineMaxLen Maximum length of line
    /// @param fileCurPos Current position in file
    /// @return true if successful
    String getFileLine(const String& fileSystemStr, const String& filename, uint32_t startFilePos, uint32_t lineMaxLen, uint32_t& fileCurPos);

    // Open file
    FILE* fileOpen(const String& fileSystemStr, const String& filename, bool writeMode, uint32_t seekToPos, bool seekFromEnd = false);

    // Close file
    bool fileClose(FILE* pFile, const String& fileSystemStr, const String& filename, bool fileModified);

    // Read from file
    uint32_t fileRead(FILE* pFile, uint8_t* pBuf, uint32_t readLen);

    // Read from file
    SpiramAwareUint8Vector fileRead(FILE* pFile, uint32_t readLen);

    // Write to file
    uint32_t fileWrite(FILE* pFile, const uint8_t* pBuf, uint32_t writeLen);

    // Number and total duration of slow writes (since startup). A slow write is usually a flash sector erase which
    // stalls all code running from flash (on both cores) for its duration - used to attribute main loop stalls
    uint32_t getSlowWriteCount() const
    {
        return _slowWriteCount.load(std::memory_order_relaxed);
    }
    uint32_t getSlowWriteMs() const
    {
        return _slowWriteMs.load(std::memory_order_relaxed);
    }
    static const uint32_t SLOW_WRITE_THRESHOLD_US = 10000;

    // Write pacing - after a slow write (a flash sector erase stalls all code running from flash, on both cores)
    // writers which can wait (e.g. file uploads, which then stop reading from the network so the sender is slowed by
    // flow control) hold off for long enough that slow writes take at most maxStallPercent of the time
    // @param maxStallPercent maximum percentage of time spent in slow writes during a transfer (0 = no pacing)
    void setWritePacing(uint32_t maxStallPercent)
    {
        _writePacingMaxStallPct = maxStallPercent < 100 ? maxStallPercent : 0;
    }
    bool isWriteHoldoffActive() const
    {
        return (_writePacingMaxStallPct > 0) &&
                ((int32_t)(_writeHoldoffUntilMs.load(std::memory_order_relaxed) - (uint32_t)millis()) > 0);
    }
    // By default writes are paced only where a flash write stops other code: not when the app runs from PSRAM
    // (CONFIG_SPIRAM_XIP_FROM_PSRAM) or the flash suspends erases and writes for reads (CONFIG_SPI_FLASH_AUTO_SUSPEND)
    // - writes are made on the file system worker, so the main loop isn't held up by them either
#if defined(CONFIG_SPIRAM_XIP_FROM_PSRAM) || defined(CONFIG_SPI_FLASH_AUTO_SUSPEND)
    static const uint32_t WRITE_PACING_MAX_STALL_PCT_DEFAULT = 0;
#else
    static const uint32_t WRITE_PACING_MAX_STALL_PCT_DEFAULT = 30;
#endif

    // Get file position
    uint32_t filePos(FILE* pFile);

    // Set file position
    bool fileSeek(FILE* pFile, uint32_t seekPos);
    
    // Get temporary file name
    String getTempFileName();

    // Get file system size and bytes used (false if not known - e.g. an SD card's used bytes are still being computed)
    bool getFileSystemSize(const String& fileSystemStr, uint64_t& fsSizeBytes, uint64_t& fsUsedBytes);
    
private:

    // Slow writes
    std::atomic<uint32_t> _slowWriteCount{0};
    std::atomic<uint32_t> _slowWriteMs{0};

    // Write pacing
    uint32_t _writePacingMaxStallPct = WRITE_PACING_MAX_STALL_PCT_DEFAULT;
    std::atomic<uint32_t> _writeHoldoffUntilMs{0};

    // File system settings
    LocalFileSystemType _localFsType = LOCAL_FS_DISABLE;
    bool _defaultToSDIfAvailable = false;
    bool _sdIsOk = false;
    bool _cacheFileSystemInfo = false;

    // If true the (potentially slow) SD used-bytes scan is started at boot;
    // otherwise it is started lazily on first use of the SD card. Either way the
    // scan runs on a background task so it never stalls the caller.
    bool _sdScanUsedAtBoot = false;
    RaftThreadHandle _sdUsedScanTaskHandle = RAFT_THREAD_HANDLE_INVALID;
    RaftAtomicBool _sdUsedScanStarted = {0};

    // SD card
    void* _pSDCard = nullptr;
    uint32_t _sdFreqKHz = 20000;

    // Cached file info
    class CachedFileInfo
    {
    public:
        std::basic_string<char, std::char_traits<char>, SpiramAwareAllocator<char>> fileName;
        uint32_t fileSize = 0;
        bool isDir = false;
        bool isValid = false;
    };
    class CachedFileSystem
    {
    public:
        std::basic_string<char, std::char_traits<char>, SpiramAwareAllocator<char>> fsName;
        std::basic_string<char, std::char_traits<char>, SpiramAwareAllocator<char>> fsBase;
        std::list<CachedFileInfo, SpiramAwareAllocator<CachedFileInfo>> cachedRootFileList;
        // 64-bit so capacities and usage for cards larger than 4GB do not overflow
        uint64_t fsSizeBytes = 0;
        uint64_t fsUsedBytes = 0;
        // A refresh of this cache is queued on the file system worker
        std::atomic<bool> cacheRefreshQueued{false};
        RaftAtomicBool isSizeInfoValid = {0};
        // Used-bytes info is computed separately from total size because on SD
        // (FAT) cards it can require a full FAT scan (f_getfree) taking several
        // seconds. It is therefore populated lazily off the boot/main-loop path.
        RaftAtomicBool isUsedInfoValid = {0};
        RaftAtomicBool isFileInfoValid = {0};
        RaftAtomicBool isFileInfoSetup = {0};
        RaftAtomicBool isUsed = {0};
    };
    CachedFileSystem _sdFsCache;
    CachedFileSystem _localFsCache;

    // Mutex controlling access to file system
    // A lock for each file system, so that a slow write to one (e.g. a file upload written on the file system
    // worker) doesn't hold up access to the other
    mutable RaftMutex _localFsMutex;
    mutable RaftMutex _sdFsMutex;
    RaftMutex& fsMutex(const char* nameOfFS) const;
    RaftMutex& fsMutex(const String& nameOfFS, const String& filename) const;
    RaftMutex& pathMutex(const char* path) const;
    RaftMutex& fileMutex(FILE* pFile) const;

    // Files open on the SD card (fileMutex() gives the lock for a file from these)
    std::vector<FILE*> _sdOpenFiles;
    mutable RaftMutex _openFilesMutex;

    // File system partition name
    String _fsPartitionName;

public:
    // The file system a filename names at its start - "local/...", "/local/...", "sd/..." or "/sd/..." (or just the
    // file system's name) - or nullptr if it doesn't name one. Only the start counts: "logs/sd/x.csv" is a file
    // in a folder called sd
    static const char* fileSystemNamedIn(const String& filename);

private:
    bool checkFileSystem(const String& fileSystemStr, String& fsName) const;
    String getFilePath(const String& nameOfFS, const String& filename) const;
    void localFileSystemSetup(bool formatIfCorrupt);
#ifdef FILE_SYSTEM_SUPPORTS_LITTLEFS
    bool localFileSystemSetupLittleFS(bool formatIfCorrupt);
#endif
#ifdef RAFT_FILESYSTEM_HAS_SPIFFS
    bool localFileSystemSetupSPIFFS(bool formatIfCorrupt);
#endif
    bool sdFileSystemSetup(bool enableSD, int sdMOSIPin, int sdMISOPin, int sdCLKPin, int sdCSPin);
    bool fileInfoCacheToJSON(const char* req, CachedFileSystem& cachedFs, const String& folderStr, String& respStr);
    bool fileInfoGenImmediate(const char* req, CachedFileSystem& cachedFs, const String& folderStr, String& respStr);
    bool fileSysInfoUpdateCache(const char* req, CachedFileSystem& cachedFs, String& respStr);
    void sdUpdateUsedBytes(CachedFileSystem& cachedFs);
    void sdRequestUsedBytesUpdate(CachedFileSystem& cachedFs);
    static void sdUsedBytesScanTaskStatic(void* pArg);
    void markFileCacheDirty(const String& fsName, const String& filename);
    void fileSystemCacheService(CachedFileSystem& cachedFs);
    bool fileSystemCacheNeedsService(CachedFileSystem& cachedFs);
    void fileSystemCacheQueueRefresh(CachedFileSystem& cachedFs);
    static const uint32_t CACHE_REFRESH_MAX_STEPS = 100;
    String formatJSONFileInfo(const char* req, CachedFileSystem& cachedFs, const String& fileListStr, const String& rootFolder);
    static const uint32_t SERVICE_COUNT_FOR_CACHE_PRIMING = 10;

    // Background task used to compute SD used-bytes (f_getfree can take seconds)
    static const uint32_t SD_USED_SCAN_TASK_STACK_BYTES = 4096;
    static const int SD_USED_SCAN_TASK_PRIORITY = 5;

    // File system name
    static constexpr const char* LOCAL_FILE_SYSTEM_NAME = "local";
    static constexpr const char* LOCAL_FILE_SYSTEM_BASE_PATH = "/local";
    static constexpr const char* LOCAL_FILE_SYSTEM_ALT_NAME = "spiffs";
    static constexpr const char* SD_FILE_SYSTEM_NAME = "sd";
    static constexpr const char* SD_FILE_SYSTEM_BASE_PATH = "/sd";
    static constexpr const char* LOCAL_FILE_SYSTEM_PARTITION_LABEL = "fs";
    static constexpr const char* LOCAL_FILE_SYSTEM_PARTITION_LABEL_ALT = "spiffs";

    // Debug
    static constexpr const char* MODULE_PREFIX = "FileSys";
};

extern FileSystem fileSystem;

// ESPFileUpdater 2.0.0 -- Created by Trip5 : https://github.com/trip5/ESPFileUpdater

#pragma once

#include <Arduino.h>
#include <FS.h>
#include <WiFiClient.h>

// ---------------------------------------------------------------------------------------------
// Per-core glue.
//
// The differences between Arduino-ESP32 and Arduino-ESP8266 that the library has to care about:
//
//   * the TLS stack.  ESP32 ships mbedtls, which also exposes its allocator so the heap gate can
//     ask the allocator the handshake will actually use.  ESP8266 ships BearSSL and has no mbedtls
//     at all, so an unconditional include of <mbedtls/sha256.h> would not compile there.
//   * SHA256.  mbedtls on ESP32, br_sha256 on ESP8266.
//   * the TLS memory geometry.  mbedtls sizes its own record buffers; BearSSL is given them
//     explicitly through setBufferSizes() and has a smaller footprint.  Defined below.
//
// Everything below is #if-guarded, so the ESP32 path behaves exactly as it did before the ESP8266 port.
// ---------------------------------------------------------------------------------------------

#if defined(ESP8266)
  #include <ESP8266WiFi.h>
  #include <ESP8266HTTPClient.h>       // there is no HTTPClient.h on this core
  #include <WiFiClientSecureBearSSL.h>
  #include <bearssl/bearssl_hash.h>

  // ESP32's FS spells these; ESP8266 opens by mode string.
  #ifndef FILE_READ
    #define FILE_READ "r"
  #endif
  #ifndef FILE_WRITE
    #define FILE_WRITE "w"
  #endif
#else
  #include <WiFi.h>
  #include <WiFiClientSecure.h>
  #include <HTTPClient.h>
  #include <mbedtls/platform.h>  // mbedtls_calloc/free, so the heap gate can ask the allocator TLS will use
  #include <mbedtls/sha256.h>

  // Compatibility for mbedtls_sha256_*_ret functions (for older ESP32 Arduino cores)
  #if !defined(mbedtls_sha256_starts_ret)
    #define mbedtls_sha256_starts_ret mbedtls_sha256_starts
    #define mbedtls_sha256_update_ret mbedtls_sha256_update
    #define mbedtls_sha256_finish_ret mbedtls_sha256_finish
  #endif
#endif

#ifdef ETH
  #include <ETH.h>
#endif

// One incremental SHA256, whichever stack the core has.  Kept as a class so calculateFileHash() and
// calculateStreamHash() read exactly as they did, with no per-platform branching in the body.
class ESPFileUpdaterSha256 {
 public:
  void begin() {
#if defined(ESP8266)
    br_sha256_init(&_ctx);
#else
    mbedtls_sha256_init(&_ctx);
    mbedtls_sha256_starts_ret(&_ctx, 0);
#endif
  }

  void update(const void* data, size_t len) {
#if defined(ESP8266)
    br_sha256_update(&_ctx, data, len);
#else
    mbedtls_sha256_update_ret(&_ctx, (const uint8_t*)data, len);
#endif
  }

  // Writes the 32-byte digest and releases whatever the stack allocated for the context.
  void finish(uint8_t out[32]) {
#if defined(ESP8266)
    br_sha256_out(&_ctx, out);
#else
    mbedtls_sha256_finish_ret(&_ctx, out);
    mbedtls_sha256_free(&_ctx);
#endif
  }

  // For the one path that abandons a hash halfway through.
  void abandon() {
#if !defined(ESP8266)
    mbedtls_sha256_free(&_ctx);
#endif
  }

 private:
#if defined(ESP8266)
  br_sha256_context _ctx;
#else
  mbedtls_sha256_context _ctx;
#endif
};

// The largest contiguous block the heap can hand out.  A handshake fails on the largest piece, not the
// total, and the two cores spell the accessor differently.
inline uint32_t espFileUpdaterLargestBlock() {
#if defined(ESP8266)
  return ESP.getMaxFreeBlockSize();
#else
  return ESP.getMaxAllocHeap();
#endif
}

// Trace one step of the fetch, so a crash inside it can be attributed to the call that never returned.
// Only called when the caller asks for verbose output.
//
// "Loop task stack left" is ESP.getFreeContStack(): the remaining stack of the Arduino loop() task, whose
// "cont" name is short for continuation, NOT for contiguous memory. It answers a different question from
// the heap - whether a deep TLS call chain can run at all - and 4096 bytes is what there is to start with.
// "Largest block" is the biggest single allocation still available, which is what a contiguous request
// either gets or does not.
inline void espFileUpdaterTrace(const String& localPath, const char* step) {
#if defined(ESP8266)
  const uint32_t stackLeft = (uint32_t)ESP.getFreeContStack();
#else
  const uint32_t stackLeft = 0;
#endif
  Serial.printf("[ESPFileUpdater: %s] [Trace] %s: loop task stack left %u bytes, heap free %u, "
                "largest block %u\n",
      localPath.c_str(), step, (unsigned)stackLeft, (unsigned)ESP.getFreeHeap(),
      (unsigned)espFileUpdaterLargestBlock());
}

// BearSSL needs its record buffers named explicitly; mbedtls sizes its own.
//
// The receive buffer is the largest single allocation a transfer makes, and it is held for the whole of
// it.  The core clamps the request to 512..16384 and then adds MAX_IN_OVERHEAD (325 bytes), so a request
// of 8192 is allocated as 8517.  A few-KB file is the common case, so 8192 leaves the rest of a ~30 KB
// boot heap for lwIP to keep allocating transmit pbufs while the handshake runs.  The core's own default
// of 16384 becomes 16709 and does not: with that much held, lwIP's next transmit pbuf can come back
// null and tcp_output_alloc_header_common then copies a header through it (exception 29 in ROM memcpy,
// excvaddr 0).  If a server sends a record larger than the buffer the failure is a clean record
// overflow rather than a shortage, so erring small is the safe direction.
#define ESPFILEUPDATER_RECORD_OVERHEAD 325
#ifdef ESPFILEUPDATER_TLS_RX
  #define ESPFILEUPDATER_TLS_RX_BYTES ESPFILEUPDATER_TLS_RX
#else
  #define ESPFILEUPDATER_TLS_RX_BYTES 8192
#endif

// The pre-flight probe asks the allocator for one record buffer - the configured receive buffer, the
// core's overhead and this margin - and, beside it, the bytes of BearSSL client state below.  The margin
// is deliberate: the probe is meant to refuse early, not to measure the allocation to the byte.  3771
// makes the probe 12288 bytes for the default 8192 buffer, and it follows the buffer when that changes.
#ifndef ESPFILEUPDATER_PROBE_MARGIN
  #define ESPFILEUPDATER_PROBE_MARGIN 3771
#endif
#define ESPFILEUPDATER_PROBE_STATE 4096

// The contiguous heap a TLS handshake needs on this core, in one number.
//
// ESP32: mbedtls sizes its own record buffers: two of MBEDTLS_SSL_MAX_CONTENT_LEN (16384) plus about
// 8 KB of context is 40960, so 40000 is that sum rounded down.  It is a constant rather than derived
// from the macro because IDF 5.x moved the record sizes to CONFIG_* symbols, so a derivation would be
// silently wrong on one core generation and right on another.
//
// ESP8266: the record buffer the probe asks for, plus the client state it asks for beside it.
#ifndef ESPFILEUPDATER_MIN_HEAP_FOR_SSL
  #if defined(ESP8266)
    #define ESPFILEUPDATER_MIN_HEAP_FOR_SSL \
        (ESPFILEUPDATER_TLS_RX_BYTES + ESPFILEUPDATER_RECORD_OVERHEAD + \
         ESPFILEUPDATER_PROBE_MARGIN + ESPFILEUPDATER_PROBE_STATE)
  #else
    #define ESPFILEUPDATER_MIN_HEAP_FOR_SSL 40000
  #endif
#endif

// How much heap to hold aside while HTTPClient is being set up, so nothing else can fragment the pool
// between the probe and the handshake.  The reserve is for a device whose heap has a second allocator -
// a task streaming audio in the background, for instance - which can take or fragment the block between
// the probe and the handshake.  It is not needed where the fetch is the only thing allocating, and it
// costs what it holds:
//
// ESP32 defaults it on, at ESPFILEUPDATER_MIN_HEAP_FOR_SSL.  ESP8266 defaults it off: with about 32 KB
// free at boot, holding a 20,000-byte reserve left the SDK's WiFi driver too little to receive with,
// and it copied a frame into a null destination - exception 29 inside ROM memcpy, excvaddr 0 - which
// reset the chip, and the fetch that never completed repeated it on every boot.  A sketch that does have
// a second allocator on ESP8266 can call setSSLReserve(true), and should weigh that against its heap.
#ifndef ESPFILEUPDATER_SSL_RESERVE
  #if defined(ESP8266)
    #define ESPFILEUPDATER_SSL_RESERVE 0
  #else
    #define ESPFILEUPDATER_SSL_RESERVE ESPFILEUPDATER_MIN_HEAP_FOR_SSL
  #endif
#endif

inline void espFileUpdaterTuneTls(WiFiClientSecure& client, size_t rxBytes) {
#if defined(ESP8266)
  client.setBufferSizes((int)rxBytes, 512);
#else
  (void)client;
  (void)rxBytes;
#endif
}

// Start a request.  ESP8266 removed the one-argument HTTPClient::begin(), so every request has to
// name its client there; and since the client this library creates carries no trust anchors,
// "_insecure == false" can only mean "as secure as this image allows", which is still BearSSL
// without a pinned CA.  On ESP32 the original two-branch behaviour is kept byte for byte.
inline void espFileUpdaterBeginHttp(HTTPClient& http, WiFiClientSecure& secure, const String& url, bool insecure) {
#if defined(ESP8266)
  if (insecure) secure.setInsecure();
  http.begin(secure, url);
#else
  if (insecure) {
    secure.setInsecure();
    http.begin(secure, url);
  } else {
    http.begin(url);
  }
#endif
}

/// @brief Class for updating files on ESP devices from a remote HTTP source.
///
/// Names derived from the local path, one character each so the caller's name keeps as much of the file
/// system limit as possible (SPIFFS and ESP8266 LittleFS allow 31 characters):
///   <path>!  metadata: date-stamp, hash and size, one per tracked file
///   <path>$  the in-flight download
///   <path>~  the previous file, held aside only during the swap
/// Leftovers under these names, and under the ".meta", ".tmp" and ".bak" names used up to 1.5.x, are removed
/// before a download starts.
class ESPFileUpdater {
public:

// new setters to override defaults at runtime
  void setMaxSize(size_t bytes)       { _maxSize = bytes; }
  void setTimeout(uint32_t ms)        { _timeout = ms; }
  void setUserAgent(const String& ua) { _userAgent = ua; }
  void setInsecure(bool insecure)     { _insecure = insecure; }
  void setBuffer(size_t bytes)        { _bufferSize = bytes; }
  void setYieldInterval(uint32_t ms)  { _yieldInterval = ms; }
  void setReadDeadline(uint32_t ms)   { _readDeadlineMs = ms; }
  void setRetryCount(uint8_t count)   { _retryCount = count; }
  void setRetryDelay(uint32_t ms)     { _retryDelay = ms; }
  void setTLSBufferSize(size_t bytes) { _tlsRxBytes = bytes; }
  void setSSLReserve(bool enabled)    { _sslReserve = enabled; }
  void setSSLReserveBytes(size_t bytes) { _sslReserveBytes = bytes; _sslReserve = (bytes > 0); }

  /// @brief Status codes for update attempts.
  enum UpdateStatus {
    UPDATED,              ///< File was updated.
    MAX_AGE_NOT_REACHED,  ///< Max age not reached, update skipped.
    NOT_MODIFIED,         ///< File is already up-to-date.
    SERVER_ERROR,         ///< Server error or unreachable.
    FILE_NOT_FOUND,       ///< Remote file not found (404).
    FS_ERROR,             ///< Filesystem error.
    TIME_ERROR,           ///< System time not set.
    NETWORK_ERROR,        ///< Network connection not ready.
    CONNECTION_FAILED,    ///< Library connection error
    OUT_OF_MEMORY         ///< Insufficient heap memory
  };

  /// @brief Construct a new ESPFileUpdater object.
  /// @param fs Reference to the filesystem (SPIFFS, LittleFS, etc.)
  ESPFileUpdater(fs::FS& fs);

  /// @brief Check and update a file from a remote URL, with optional max-age and verbose logging.
  /// @param localPath Path to the local file.
  /// @param remoteURL URL of the remote file.
  /// @param maxAge Optional: max age string (e.g., "12h", "5 days", "2weeks", "1 month" - may be specified as abbreviations: h, hr, d, wk, w, mo, m)
  /// @param verbose Optional: enable verbose logging.  Errors that end an update are logged whether this is set or not.
  /// @return UpdateStatus indicating the result.
  UpdateStatus checkAndUpdate(const String& localPath, const String& remoteURL, const String& maxAge = "", bool verbose = false);

  /// @brief Check and update a file from a remote URL, with verbose logging.
  /// @param localPath Path to the local file.
  /// @param remoteURL URL of the remote file.
  /// @param verbose Enable verbose logging.  Errors that end an update are logged whether this is set or not.
  /// @return UpdateStatus indicating the result.
  UpdateStatus checkAndUpdate(const String& localPath, const String& remoteURL, bool verbose);

private:
  fs::FS& _fs;
  size_t   _maxSize       = 102400;    // 100 KB max stream size for hashing
  uint32_t _timeout       = 15000;     // 15000ms / 15s for timeout (for each check)
#if defined(ESP8266)
  // On by default here, and it is not a preference: the BearSSL client this library creates has no
  // default trust anchor and the library installs none, so a certificate check there can only fail.
  // The connection is encrypted either way; without an anchor the peer is not proven.  See README,
  // "Memory and the TLS Handshake".
  bool     _insecure      = true;      // insecure mode enabled (encrypted, peer unauthenticated)
#else
  bool     _insecure      = false;     // insecure mode enabled
#endif
  size_t   _bufferSize    = 2048;      // buffer size for reading/writing during downloads
  uint32_t _yieldInterval = 20;        // yield every X milliseconds (time-based for consistent responsiveness)
  uint32_t _readDeadlineMs = 15000;    // total wait allowed within one chunk before the body is called truncated
  uint8_t  _retryCount    = 2;         // number of retries on transient failures
  uint32_t _retryDelay    = 2000;      // delay between retries in ms
  String   _userAgent = "ESPFileUpdater/2.0.0 (https://github.com/trip5/ESPFileUpdater)";
  size_t   _tlsRxBytes      = ESPFILEUPDATER_TLS_RX_BYTES;   // BearSSL receive buffer request (ESP8266)
  bool     _sslReserve      = (ESPFILEUPDATER_SSL_RESERVE > 0);  // hold the reserve through setup
  size_t   _sslReserveBytes = ESPFILEUPDATER_SSL_RESERVE;    // 0 with _sslReserve: derived from the geometry

  /// @brief Bytes to hold aside for the handshake, 0 when the reserve is off.
  size_t sslReserveSize() const {
    if (!_sslReserve) return 0;
    if (_sslReserveBytes > 0) return _sslReserveBytes;
#if defined(ESP8266)
    return _tlsRxBytes + ESPFILEUPDATER_RECORD_OVERHEAD + ESPFILEUPDATER_PROBE_MARGIN +
           ESPFILEUPDATER_PROBE_STATE;
#else
    return ESPFILEUPDATER_MIN_HEAP_FOR_SSL;
#endif
  }

  /// @brief Wait until the filesystem is ready (SPIFFS mounted).
  /// @return true if ready, false if timeout.
  bool waitForSystemReadyFS();
  /// @brief Wait until the system time is set.
  /// @return true if ready, false if timeout.
  bool waitForSystemReadyTime();
  
  static bool networkIsConnected() {
    if (WiFi.isConnected()) return true;
  #ifdef ETH
    if (ETH.linkUp()) return true;
  #endif
    return false;
  }

  /// @brief Wait until Network is connected (WL_CONNECTED).
  /// @return true if ready, false if timeout.
  bool waitForSystemReadyNetwork();

  /// @brief Get the metadata file path for a given file: the local path with "!" appended.
  /// @param filePath Path to the local file.
  /// @return Path to the metadata file.
  String metaPath(const String& filePath);

  /// @brief Read the last-modified value from the metadata file.
  /// @param metaPath Path to the metadata file.
  /// @return Last-modified string.
  String readMetaLastModified(const String& metaPath);

  /// @brief Read the hash value from the metadata file.
  /// @param metaPath Path to the metadata file.
  /// @return Hash string.
  String readMetaHash(const String& metaPath);

  /// @brief Read the recorded file size from the metadata file.
  /// @param metaPath Path to the metadata file.
  /// @return Size as a string, empty when the file predates size tracking.
  String readMetaSize(const String& metaPath);

  /// @brief Read the original URL from the metadata file.
  /// @param metaPath Path to the metadata file.
  /// @return URL string.
  String readMetaURL(const String& metaPath);

  /// @brief Write the metadata file with URL, last-modified, hash and file size.
  /// @param metaPath Path to the metadata file.
  /// @param url Source URL.
  /// @param lastModified Last-modified string (epoch seconds).
  /// @param sha256 SHA256 hash string.
  /// @param fileSize Verified size of the file on disk, in bytes.
  /// @return true if successful, false otherwise.
  bool writeMeta(const String& metaPath, const String& url, const String& lastModified,
                 const String& sha256, size_t fileSize);

  /// @brief Copy an HTTP response body into a file, verifying that it is complete.
  ///        Short writes, truncated bodies, missing terminal chunks and framing
  ///        errors are all treated as failures.
  /// @param stream Response byte stream.
  /// @param filePath Destination file (created/truncated).
  /// @param chunked true when the body may use chunked transfer encoding.
  /// @param contentLength Expected body length from Content-Length, or -1 when unknown.
  /// @param bytesWritten Output: payload bytes written to the file.
  /// @param storageError Output: true when the failure was a filesystem/write error.
  /// @param localPath Path used only for log prefixes.
  /// @param verbose Enable verbose logging.
  /// @return true only when every byte was received and written.
  bool copyBodyToFile(WiFiClient& stream, const String& filePath, bool chunked,
                      int32_t contentLength, size_t& bytesWritten, bool& storageError,
                      const String& localPath, bool verbose);

  /// @brief Install a verified temp file next to a destination file.
  ///        The metadata file is invalidated before the old file is moved aside, and the
  ///        previous file is restored if the install or its verification fails.
  /// @param localPath Destination path.
  /// @param tmpPath Verified temp file to install.
  /// @param expectedSize Size the installed file must have.
  /// @param verbose Enable verbose logging.
  /// @return true if the destination now holds exactly expectedSize bytes.
  bool swapInVerifiedFile(const String& localPath, const String& tmpPath, size_t expectedSize, bool verbose);

  /// @brief Parse a chunk-size line from a chunked transfer.
  /// @param line Chunk-size line, possibly with a chunk extension.
  /// @return Chunk size in bytes (0 for the terminal chunk), or -1 if not valid framing.
  static long parseChunkSizeLine(const String& line);

  /// @brief Calculate the SHA256 hash of a file.
  /// @param file Open file handle.
  /// @return SHA256 hash string.
  String calculateFileHash(File& file);

  /// @brief Calculate the SHA256 hash of a stream.
  /// @param stream WiFiClient stream.
  /// @param maxBytes Maximum bytes to read.
  /// @param chunked true when the body may use chunked transfer encoding.
  /// @return SHA256 hash string, or empty when the body could not be read reliably.
  String calculateStreamHash(WiFiClient& stream, size_t maxBytes, bool chunked);

  /// @brief Ensure every directory level of a given path exists.
  ///        LittleFS keeps real directories, so a nested path needs each level created in turn;
  ///        SPIFFS treats directories as cosmetic and never needed this.
  /// @param path File path.
  /// @return true if the directory exists or was created, false otherwise.
  bool ensureDirExists(const String& path);

  /// @brief Check if a file exists.
  /// @param path File path.
  /// @return true if file exists, false otherwise.
  bool fileExists(const String& path);

  /// @brief Parse a max-age string (e.g., "7d") to seconds.
  /// @param maxAgeStr Max-age string.
  /// @return Number of seconds.
  time_t parseMaxAge(const String& maxAgeStr);

  /// @brief Parse the last-modified time from the metadata file.
  /// @param metaPath Path to the metadata file.
  /// @return Time as epoch seconds.
  time_t parseMetaTime(const String& metaPath);

  /// @brief Determine if the remote file is newer than the local file.
  /// @param localPath Path to the local file.
  /// @param url Remote file URL.
  /// @param lastModified Last-modified string from server.
  /// @param remoteSize Size reported by the server, or -1 when unknown.
  /// @param newLastModified Output: new last-modified string.
  /// @param remoteHash Output: remote file hash.
  /// @param verbose Enable verbose logging.
  /// @return UpdateStatus indicating if update is needed.
  UpdateStatus isRemoteFileNewer(const String& localPath, const String& url,
                                 const String& lastModified,
                                 int32_t remoteSize,
                                 String& newLastModified,
                                 String& remoteHash,
                                 bool verbose);
};

#ifndef _PAINLESS_MESH_OTA_UPLOAD_HPP_
#define _PAINLESS_MESH_OTA_UPLOAD_HPP_

#include "painlessmesh/configuration.hpp"

#if defined(PAINLESSMESH_ENABLE_EXTERNAL_OTA_UPLOAD) && \
    defined(PAINLESSMESH_ENABLE_OTA)

#define PAINLESSMESH_HAS_EXTERNAL_OTA_UPLOAD 1

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <functional>
#include <memory>

#include "painlessmesh/ota.hpp"

namespace painlessmesh {
namespace plugin {
namespace ota {

/** Metadata supplied by the external transport before an upload starts. */
struct ExternalUploadRequest {
  TSTRING role = "";
  TSTRING hardware = "";
  size_t size = 0;
  size_t partSize = 1024;
  bool forced = false;
  TSTRING expectedMd5 = "";
};

enum class ExternalUploadState : uint8_t {
  Idle,
  Receiving,
  Ready,
  Offering,
  Failed,
  Cancelled
};

enum class ExternalUploadError : uint8_t {
  None,
  Busy,
  Unauthorized,
  InvalidRequest,
  TooLarge,
  Timeout,
  Storage,
  DigestMismatch,
  ValidationFailed,
  NotReady
};

struct ExternalUploadStatus {
  ExternalUploadState state = ExternalUploadState::Idle;
  ExternalUploadError error = ExternalUploadError::None;
  size_t bytesReceived = 0;
  size_t bytesTotal = 0;
  TSTRING md5 = "";
};

/**
 * Application-owned firmware storage.
 *
 * write() is sequential; read() is random access and is retained while the
 * existing OTA sender serves requests. All callbacks must remain valid until
 * the upload controller is reset or destroyed, and until its offer task ends.
 */
struct ExternalUploadStorage {
  std::function<bool(const ExternalUploadRequest&)> begin = nullptr;
  std::function<size_t(size_t offset, const uint8_t* data, size_t length)>
      write = nullptr;
  std::function<size_t(size_t offset, uint8_t* data, size_t length)> read =
      nullptr;
  std::function<bool()> commit = nullptr;
  std::function<void()> abort = nullptr;
};

namespace detail {

// MD5 is retained for compatibility with ota::Announce. It detects transfer
// corruption; it is not a firmware signature or a publisher identity check.
class ExternalUploadMd5 {
 public:
  ExternalUploadMd5() { reset(); }

  void reset() {
    state_[0] = 0x67452301UL;
    state_[1] = 0xefcdab89UL;
    state_[2] = 0x98badcfeUL;
    state_[3] = 0x10325476UL;
    bitLength_ = 0;
    buffered_ = 0;
  }

  void update(const uint8_t* data, size_t length) {
    bitLength_ += static_cast<uint64_t>(length) * 8ULL;
    while (length > 0) {
      const size_t available = sizeof(buffer_) - buffered_;
      const size_t count = length < available ? length : available;
      memcpy(buffer_ + buffered_, data, count);
      buffered_ += count;
      data += count;
      length -= count;
      if (buffered_ == sizeof(buffer_)) {
        transform(buffer_);
        buffered_ = 0;
      }
    }
  }

  void finish(char output[33]) {
    const uint64_t originalBitLength = bitLength_;
    uint8_t padding[64] = {0x80};
    const size_t paddingLength = buffered_ < 56 ? 56 - buffered_
                                                : 120 - buffered_;
    update(padding, paddingLength);
    uint8_t lengthBytes[8];
    for (size_t i = 0; i < sizeof(lengthBytes); ++i) {
      lengthBytes[i] = static_cast<uint8_t>(originalBitLength >> (8 * i));
    }
    update(lengthBytes, sizeof(lengthBytes));

    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 4; ++i) {
      for (size_t j = 0; j < 4; ++j) {
        const uint8_t byte = static_cast<uint8_t>(state_[i] >> (8 * j));
        output[(i * 4 + j) * 2] = digits[byte >> 4];
        output[(i * 4 + j) * 2 + 1] = digits[byte & 0x0f];
      }
    }
    output[32] = '\0';
  }

 private:
  static uint32_t rotateLeft(uint32_t value, uint32_t amount) {
    return (value << amount) | (value >> (32 - amount));
  }

  void transform(const uint8_t block[64]) {
    static const uint32_t shifts[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    static const uint32_t constants[64] = {
        0xd76aa478UL, 0xe8c7b756UL, 0x242070dbUL, 0xc1bdceeeUL,
        0xf57c0fafUL, 0x4787c62aUL, 0xa8304613UL, 0xfd469501UL,
        0x698098d8UL, 0x8b44f7afUL, 0xffff5bb1UL, 0x895cd7beUL,
        0x6b901122UL, 0xfd987193UL, 0xa679438eUL, 0x49b40821UL,
        0xf61e2562UL, 0xc040b340UL, 0x265e5a51UL, 0xe9b6c7aaUL,
        0xd62f105dUL, 0x02441453UL, 0xd8a1e681UL, 0xe7d3fbc8UL,
        0x21e1cde6UL, 0xc33707d6UL, 0xf4d50d87UL, 0x455a14edUL,
        0xa9e3e905UL, 0xfcefa3f8UL, 0x676f02d9UL, 0x8d2a4c8aUL,
        0xfffa3942UL, 0x8771f681UL, 0x6d9d6122UL, 0xfde5380cUL,
        0xa4beea44UL, 0x4bdecfa9UL, 0xf6bb4b60UL, 0xbebfbc70UL,
        0x289b7ec6UL, 0xeaa127faUL, 0xd4ef3085UL, 0x04881d05UL,
        0xd9d4d039UL, 0xe6db99e5UL, 0x1fa27cf8UL, 0xc4ac5665UL,
        0xf4292244UL, 0x432aff97UL, 0xab9423a7UL, 0xfc93a039UL,
        0x655b59c3UL, 0x8f0ccc92UL, 0xffeff47dUL, 0x85845dd1UL,
        0x6fa87e4fUL, 0xfe2ce6e0UL, 0xa3014314UL, 0x4e0811a1UL,
        0xf7537e82UL, 0xbd3af235UL, 0x2ad7d2bbUL, 0xeb86d391UL};

    uint32_t words[16];
    for (size_t i = 0; i < 16; ++i) {
      words[i] = static_cast<uint32_t>(block[i * 4]) |
                 (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
                 (static_cast<uint32_t>(block[i * 4 + 2]) << 16) |
                 (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
    }

    uint32_t a = state_[0];
    uint32_t b = state_[1];
    uint32_t c = state_[2];
    uint32_t d = state_[3];
    for (size_t i = 0; i < 64; ++i) {
      uint32_t f = 0;
      size_t wordIndex = 0;
      if (i < 16) {
        f = (b & c) | ((~b) & d);
        wordIndex = i;
      } else if (i < 32) {
        f = (d & b) | ((~d) & c);
        wordIndex = (5 * i + 1) % 16;
      } else if (i < 48) {
        f = b ^ c ^ d;
        wordIndex = (3 * i + 5) % 16;
      } else {
        f = c ^ (b | (~d));
        wordIndex = (7 * i) % 16;
      }
      const uint32_t previousD = d;
      d = c;
      c = b;
      b += rotateLeft(a + f + constants[i] + words[wordIndex], shifts[i]);
      a = previousD;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
  }

  uint32_t state_[4] = {0, 0, 0, 0};
  uint64_t bitLength_ = 0;
  uint8_t buffer_[64] = {0};
  size_t buffered_ = 0;
};

}  // namespace detail

/**
 * Transport-independent external firmware ingestion for a bridge.
 *
 * The object is not thread-safe: begin/write/finish/offer/poll/reset must be
 * called from the same Arduino loop context. It and its storage must outlive
 * the mesh's OTA send registration and any active offer task. Destroying the
 * controller stops its offer and makes any retained reader a harmless no-op.
 */
class ExternalUpload {
 public:
  using Authorize = std::function<bool(const ExternalUploadRequest&,
                                       const TSTRING& credential)>;
  using Validate = std::function<bool(const ExternalUploadRequest&,
                                      const TSTRING& computedMd5)>;
  using StatusCallback = std::function<void(const ExternalUploadStatus&)>;

  struct Config {
    ExternalUploadStorage storage;
    Authorize authorize = nullptr;
    Validate validate = nullptr;
    StatusCallback onStatus = nullptr;
    size_t maxImageSize = 4 * 1024 * 1024;
    uint32_t idleTimeoutMs = 30000;
    uint32_t totalTimeoutMs = 15 * 60 * 1000UL;
  };

  explicit ExternalUpload(Config config)
      : config_(config), callbackState_(std::make_shared<CallbackState>()) {
    callbackState_->owner = this;
  }

  ExternalUpload(const ExternalUpload&) = delete;
  ExternalUpload& operator=(const ExternalUpload&) = delete;

  ~ExternalUpload() {
    // The mesh has no OTA-reader removal API. Invalidate the shared
    // indirection before releasing storage so a late DataRequest is ignored.
    callbackState_->owner = nullptr;
    if (offerTask_) {
      offerTask_->setOnDisable(nullptr);
      offerTask_->disable();
      offerTask_.reset();
    }
    if (storageActive_ && config_.storage.abort) config_.storage.abort();
  }

  ExternalUploadError begin(const ExternalUploadRequest& request,
                            const TSTRING& credential) {
    if (status_.state != ExternalUploadState::Idle)
      return ExternalUploadError::Busy;
    if (request.size > config_.maxImageSize)
      return fail(ExternalUploadError::TooLarge);
    if (!validConfiguration() || !validRequest(request))
      return fail(ExternalUploadError::InvalidRequest);
    // Authorization always precedes storage allocation. The credential is
    // deliberately never copied into the request, status, or a log message.
    if (!config_.authorize(request, credential))
      return fail(ExternalUploadError::Unauthorized);
    storageActive_ = true;
    if (!config_.storage.begin(request))
      return fail(ExternalUploadError::Storage);

    request_ = request;
    bytesReceived_ = 0;
    digest_.reset();
    status_.md5 = "";
    status_.bytesReceived = 0;
    status_.bytesTotal = request.size;
    startedAtMs_ = millis();
    lastActivityMs_ = startedAtMs_;
    setStatus(ExternalUploadState::Receiving, ExternalUploadError::None);
    return ExternalUploadError::None;
  }

  ExternalUploadError write(const uint8_t* data, size_t length) {
    if (status_.state != ExternalUploadState::Receiving)
      return ExternalUploadError::NotReady;
    if (length == 0) return ExternalUploadError::None;
    if (data == nullptr) return fail(ExternalUploadError::InvalidRequest);
    if (length > request_.size - bytesReceived_)
      return fail(ExternalUploadError::TooLarge);
    if (config_.storage.write(bytesReceived_, data, length) != length)
      return fail(ExternalUploadError::Storage);

    digest_.update(data, length);
    bytesReceived_ += length;
    status_.bytesReceived = bytesReceived_;
    lastActivityMs_ = millis();
    return ExternalUploadError::None;
  }

  ExternalUploadError finish() {
    if (status_.state != ExternalUploadState::Receiving)
      return ExternalUploadError::NotReady;
    if (bytesReceived_ != request_.size)
      return fail(ExternalUploadError::ValidationFailed);

    char digest[33];
    digest_.finish(digest);
    status_.md5 = digest;
    if (request_.expectedMd5.length() > 0 &&
        !equalIgnoreCase(status_.md5, request_.expectedMd5))
      return fail(ExternalUploadError::DigestMismatch);
    if (config_.validate && !config_.validate(request_, status_.md5))
      return fail(ExternalUploadError::ValidationFailed);
    if (!config_.storage.commit()) return fail(ExternalUploadError::Storage);

    setStatus(ExternalUploadState::Ready, ExternalUploadError::None);
    return ExternalUploadError::None;
  }

  template <typename Mesh>
  ExternalUploadError offer(Mesh& mesh, std::shared_ptr<Task>& offerTask,
                            bool broadcasted = false) {
    if (status_.state != ExternalUploadState::Ready)
      return ExternalUploadError::NotReady;

    // PackageCallbackList appends callbacks; registering on every offer would
    // therefore answer one DataRequest more than once. Register once with the
    // maximum bounded buffer and let readPart enforce each image's partSize.
    // A controller remains tied to the first mesh for its whole lifetime.
    if (readerRegistered_ && readerMesh_ != &mesh)
      return ExternalUploadError::InvalidRequest;
    auto callbackState = callbackState_;
    if (!readerRegistered_) {
      mesh.initOTASend(
          [callbackState](DataRequest request, char* buffer) {
            if (!callbackState->owner) return size_t(0);
            return callbackState->owner->readPart(request, buffer);
          },
          1024);
      readerMesh_ = &mesh;
      readerRegistered_ = true;
    }
    offerTask_ = mesh.offerOTA(request_.role, request_.hardware, status_.md5,
                               partCount(), request_.forced, broadcasted,
                               false);
    if (!offerTask_) return ExternalUploadError::NotReady;
    offerTask = offerTask_;
    offerTask_->setOnDisable([callbackState]() {
      if (callbackState->owner) callbackState->owner->offerFinished();
    });
    setStatus(ExternalUploadState::Offering, ExternalUploadError::None);
    return ExternalUploadError::None;
  }

  void poll(uint32_t nowMs) {
    if (status_.state != ExternalUploadState::Receiving) return;
    if ((config_.idleTimeoutMs > 0 &&
         static_cast<uint32_t>(nowMs - lastActivityMs_) >=
             config_.idleTimeoutMs) ||
        (config_.totalTimeoutMs > 0 &&
         static_cast<uint32_t>(nowMs - startedAtMs_) >=
             config_.totalTimeoutMs)) {
      fail(ExternalUploadError::Timeout);
    }
  }

  void cancel() {
    if (status_.state == ExternalUploadState::Receiving) {
      discardStorage();
      setStatus(ExternalUploadState::Cancelled, ExternalUploadError::None);
    } else if (status_.state == ExternalUploadState::Failed) {
      setStatus(ExternalUploadState::Cancelled, ExternalUploadError::None);
    }
  }

  void reset() {
    if (status_.state == ExternalUploadState::Offering) return;
    if (offerTask_) {
      offerTask_->setOnDisable(nullptr);
      offerTask_->disable();
      offerTask_.reset();
    }
    discardStorage();
    request_ = ExternalUploadRequest();
    bytesReceived_ = 0;
    status_.md5 = "";
    status_.bytesReceived = 0;
    status_.bytesTotal = 0;
    setStatus(ExternalUploadState::Idle, ExternalUploadError::None);
  }

  const ExternalUploadStatus& status() const { return status_; }

 private:
  struct CallbackState {
    ExternalUpload* owner = nullptr;
  };

  bool validConfiguration() const {
    return config_.storage.begin && config_.storage.write &&
           config_.storage.read && config_.storage.commit &&
           config_.storage.abort && config_.authorize &&
           config_.maxImageSize > 0;
  }

  bool validRequest(const ExternalUploadRequest& request) const {
    if (request.size == 0 || request.size > config_.maxImageSize)
      return false;
    if (request.partSize == 0 || request.partSize > 1024) return false;
    if (request.role.length() == 0) return false;
    const char* role = request.role.c_str();
    for (size_t i = 0; i < request.role.length(); ++i) {
      if (role[i] == '_' || role[i] == '.') return false;
    }
    if (!equal(request.hardware, "ESP32") &&
        !equal(request.hardware, "ESP8266"))
      return false;
    if (request.expectedMd5.length() == 0) return true;
    if (request.expectedMd5.length() != 32) return false;
    const char* md5 = request.expectedMd5.c_str();
    for (size_t i = 0; i < request.expectedMd5.length(); ++i) {
      const char c = md5[i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
            (c >= 'A' && c <= 'F')))
        return false;
    }
    return true;
  }

  static bool equal(const TSTRING& left, const char* right) {
    return left.length() == strlen(right) &&
           memcmp(left.c_str(), right, left.length()) == 0;
  }

  static bool equalIgnoreCase(const TSTRING& left, const TSTRING& right) {
    if (left.length() != right.length()) return false;
    for (size_t i = 0; i < left.length(); ++i) {
      char a = left.c_str()[i];
      char b = right.c_str()[i];
      if (a >= 'A' && a <= 'F') a = static_cast<char>(a - 'A' + 'a');
      if (b >= 'A' && b <= 'F') b = static_cast<char>(b - 'A' + 'a');
      if (a != b) return false;
    }
    return true;
  }

  size_t partCount() const {
    return request_.size / request_.partSize +
           (request_.size % request_.partSize == 0 ? 0 : 1);
  }

  size_t readPart(const DataRequest& request, char* buffer) {
    if (status_.state != ExternalUploadState::Offering || buffer == nullptr ||
        request.md5 != status_.md5 || request.role != request_.role ||
        request.hardware != request_.hardware ||
        request.noPart != partCount() || request.compressed ||
        request.partNo >= partCount() ||
        request.partNo > request_.size / request_.partSize)
      return 0;
    const size_t offset = request.partNo * request_.partSize;
    const size_t remaining = request_.size - offset;
    const size_t length = remaining < request_.partSize ? remaining
                                                        : request_.partSize;
    if (config_.storage.read(offset, reinterpret_cast<uint8_t*>(buffer),
                             length) != length)
      return 0;
    return length;
  }

  void offerFinished() {
    if (status_.state == ExternalUploadState::Offering)
      setStatus(ExternalUploadState::Ready, ExternalUploadError::None);
  }

  ExternalUploadError fail(ExternalUploadError error) {
    discardStorage();
    setStatus(ExternalUploadState::Failed, error);
    return error;
  }

  void discardStorage() {
    if (storageActive_ && config_.storage.abort) config_.storage.abort();
    storageActive_ = false;
  }

  void setStatus(ExternalUploadState state, ExternalUploadError error) {
    status_.state = state;
    status_.error = error;
    if (config_.onStatus) config_.onStatus(status_);
  }

  Config config_;
  ExternalUploadRequest request_;
  ExternalUploadStatus status_;
  detail::ExternalUploadMd5 digest_;
  size_t bytesReceived_ = 0;
  uint32_t startedAtMs_ = 0;
  uint32_t lastActivityMs_ = 0;
  bool storageActive_ = false;
  bool readerRegistered_ = false;
  const void* readerMesh_ = nullptr;
  std::shared_ptr<Task> offerTask_ = nullptr;
  std::shared_ptr<CallbackState> callbackState_ = nullptr;
};

}  // namespace ota
}  // namespace plugin
}  // namespace painlessmesh

#endif  // PAINLESSMESH_ENABLE_EXTERNAL_OTA_UPLOAD && PAINLESSMESH_ENABLE_OTA
#endif  // _PAINLESS_MESH_OTA_UPLOAD_HPP_

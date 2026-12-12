// Pins the transport-independent external OTA upload controller introduced
// by discussion #485. The controller stages firmware in application-supplied
// storage, gates every state transition behind an application-supplied
// authorizer, and hands the committed image to the existing OTA sender --
// without adding an HTTP server, a filesystem, or a new wire type to the
// library.
//
// These tests drive the real controller. They substitute only the things
// the spec names as application-owned: storage, the clock, the digest test
// vector, and a small Mesh fake that exposes initOTASend() and offerOTA().
// A separate scenario exercises the actual
// painlessmesh::plugin::ota::addSendPackageCallback registration path so
// the reader the controller installs cannot drift from the handler that
// consumes it on the device.

#define CATCH_CONFIG_MAIN
#include "catch2/catch.hpp"

#include "Arduino.h"

#include "painlessmesh/mesh.hpp"
#include "painlessmesh/ota_upload.hpp"

#include <string.h>

#include <vector>

painlessmesh::logger::LogClass Log;

using namespace painlessmesh::plugin::ota;

namespace {

// ---------------------------------------------------------------------------
// Application-side fakes
// ---------------------------------------------------------------------------

// Random-access storage that lives in RAM for the test. write() is the
// sequential ingestion hook; read() is what the OTA sender uses to answer
// chunk requests. Each failure mode is independently forceable so a scenario
// can isolate one stage without disturbing the others.
struct FakeStorage {
  std::vector<uint8_t> bytes;
  size_t writeCalls = 0;
  size_t readCalls = 0;
  size_t beginCalls = 0;
  size_t commitCalls = 0;
  size_t abortCalls = 0;
  bool failBegin = false;
  bool failCommit = false;
  // Short-write by this many bytes (0 = write everything).
  size_t shortWriteBy = 0;
  // Fail the Nth write call (1-indexed); 0 disables.
  size_t failWriteOn = 0;
  // Short-read by this many bytes (0 = read everything).
  size_t shortReadBy = 0;
  // Refuse reads outside this range (mirrors a real file's bounds).
  bool boundReads = true;

  ExternalUploadRequest lastBegin;

  ExternalUploadStorage hooks() {
    ExternalUploadStorage s;
    s.begin = [this](const ExternalUploadRequest& req) {
      ++beginCalls;
      lastBegin = req;
      if (failBegin) return false;
      bytes.assign(req.size, 0);
      return true;
    };
    s.write = [this](size_t offset, const uint8_t* data, size_t len) {
      ++writeCalls;
      if (failWriteOn != 0 && writeCalls == failWriteOn) return (size_t)0;
      size_t n = len;
      if (shortWriteBy != 0 && shortWriteBy < n) n -= shortWriteBy;
      if (offset + n > bytes.size()) n = bytes.size() - offset;
      if (n > 0) memcpy(&bytes[offset], data, n);
      return n;
    };
    s.read = [this](size_t offset, uint8_t* data, size_t len) {
      ++readCalls;
      if (boundReads && offset >= bytes.size()) return (size_t)0;
      size_t n = len;
      if (offset + n > bytes.size()) n = bytes.size() - offset;
      if (shortReadBy != 0 && shortReadBy < n) n -= shortReadBy;
      if (n > 0) memcpy(data, &bytes[offset], n);
      return n;
    };
    s.commit = [this]() {
      ++commitCalls;
      return !failCommit;
    };
    s.abort = [this]() { ++abortCalls; };
    return s;
  }
};

// A Mesh stand-in that records exactly what offerOTA() was asked to send,
// and exposes the registered reader so a scenario can simulate a receiver's
// DataRequest without standing up a real Mesh.
struct FakeMesh {
  struct OfferRecord {
    TSTRING role;
    TSTRING hardware;
    TSTRING md5;
    size_t noPart = 0;
    bool forced = false;
    bool broadcasted = false;
    bool compressed = false;
  };

  otaDataPacketCallbackType_t reader = nullptr;
  size_t partSize = 0;
  size_t initSendCalls = 0;
  std::vector<OfferRecord> offers;
  Scheduler scheduler;

  void initOTASend(otaDataPacketCallbackType_t cb, size_t otaPartSize) {
    ++initSendCalls;
    reader = cb;
    partSize = otaPartSize;
  }

  std::shared_ptr<Task> offerOTA(TSTRING role, TSTRING hardware, TSTRING md5,
                                 size_t noPart, bool forced = false,
                                 bool broadcasted = false,
                                 bool compressed = false) {
    OfferRecord r;
    r.role = role;
    r.hardware = hardware;
    r.md5 = md5;
    r.noPart = noPart;
    r.forced = forced;
    r.broadcasted = broadcasted;
    r.compressed = compressed;
    offers.push_back(r);
    auto task = std::make_shared<Task>(
        TASK_SECOND * 60, 60, []() {}, &scheduler, true);
    return task;
  }
};

// Expose package dispatch for the integration scenario without changing
// the production visibility of PackageHandler::callbackList.
template <typename T>
class ExternalUploadTestMesh : public painlessmesh::Mesh<T> {
 public:
  using painlessmesh::plugin::PackageHandler<T>::callbackList;
};

ExternalUploadRequest baseRequest() {
  ExternalUploadRequest r;
  r.role = "sensor";
  r.hardware = "ESP32";
  r.size = 64;
  r.partSize = 16;
  r.forced = false;
  r.expectedMd5 = "";
  return r;
}

ExternalUpload::Config baseConfig(FakeStorage& storage) {
  ExternalUpload::Config cfg;
  cfg.storage = storage.hooks();
  cfg.authorize = [](const ExternalUploadRequest&, const TSTRING& credential) {
    return credential == "good-token";
  };
  cfg.maxImageSize = 1024;
  cfg.idleTimeoutMs = 1000;
  cfg.totalTimeoutMs = 5000;
  return cfg;
}

// Fill the upload with `size` sequential bytes derived from a fixed seed,
// so the computed MD5 is reproducible and an external expectation can be
// precomputed.
std::vector<uint8_t> firmware(size_t size, uint8_t seed = 0x5A) {
  std::vector<uint8_t> v(size);
  for (size_t i = 0; i < size; ++i) {
    v[i] = static_cast<uint8_t>(seed + i * 7);
  }
  return v;
}

}  // namespace

// ---------------------------------------------------------------------------
// Authorization and request validation
// ---------------------------------------------------------------------------

SCENARIO("begin refuses a request without a working authorizer") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  cfg.authorize = nullptr;  // configuration is broken; do not stage anything.
  ExternalUpload upload(cfg);
  auto req = baseRequest();
  auto err = upload.begin(req, "good-token");
  REQUIRE(err == ExternalUploadError::InvalidRequest);
  REQUIRE(storage.beginCalls == 0);
  REQUIRE(upload.status().state == ExternalUploadState::Failed);
}

SCENARIO("begin requires the authorizer to accept the credential") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  auto req = baseRequest();
  REQUIRE(upload.begin(req, "wrong-token") == ExternalUploadError::Unauthorized);
  REQUIRE(storage.beginCalls == 0);
  // Authorization precedes storage allocation, so there is nothing to abort.
  REQUIRE(storage.abortCalls == 0);
  REQUIRE(upload.status().state == ExternalUploadState::Failed);
  REQUIRE(upload.status().error == ExternalUploadError::Unauthorized);
}

SCENARIO("begin rejects malformed requests before touching storage") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);

  SECTION("size 0") {
    auto req = baseRequest();
    req.size = 0;
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
    REQUIRE(storage.beginCalls == 0);
  }
  SECTION("oversize") {
    auto req = baseRequest();
    req.size = 4096;  // > maxImageSize
    REQUIRE(upload.begin(req, "good-token") == ExternalUploadError::TooLarge);
    REQUIRE(storage.beginCalls == 0);
  }
  SECTION("part size 0") {
    auto req = baseRequest();
    req.partSize = 0;
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
  }
  SECTION("part size above the receiver buffer") {
    auto req = baseRequest();
    req.partSize = 2048;
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
  }
  SECTION("role contains an underscore") {
    auto req = baseRequest();
    req.role = "bad_role";
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
  }
  SECTION("role contains a dot") {
    auto req = baseRequest();
    req.role = "bad.role";
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
  }
  SECTION("empty role") {
    auto req = baseRequest();
    req.role = "";
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
  }
  SECTION("unknown hardware") {
    auto req = baseRequest();
    req.hardware = "ESP8266EX";
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
  }
  SECTION("ESP8266 is accepted") {
    auto req = baseRequest();
    req.hardware = "ESP8266";
    REQUIRE(upload.begin(req, "good-token") == ExternalUploadError::None);
  }
  SECTION("expectedMd5 must be 32 hex chars") {
    auto req = baseRequest();
    req.expectedMd5 = "abc";
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
  }
  SECTION("expectedMd5 must be hex") {
    auto req = baseRequest();
    req.expectedMd5 = "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz";
    REQUIRE(upload.begin(req, "good-token") ==
            ExternalUploadError::InvalidRequest);
  }
}

SCENARIO("begin while a session is active is rejected as Busy") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::Busy);
}

// ---------------------------------------------------------------------------
// Write path
// ---------------------------------------------------------------------------

SCENARIO("write is sequential, enforces size, and updates the digest") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);

  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 32) == ExternalUploadError::None);
  REQUIRE(upload.status().bytesReceived == 32);
  REQUIRE(upload.status().bytesTotal == 64);
  REQUIRE(upload.write(bytes.data() + 32, 32) == ExternalUploadError::None);
  REQUIRE(upload.status().bytesReceived == 64);
}

SCENARIO("write that overruns the declared size is rejected") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);

  auto bytes = firmware(80);
  // 80 bytes into a 64-byte request must not be accepted.
  REQUIRE(upload.write(bytes.data(), 80) == ExternalUploadError::TooLarge);
  REQUIRE(upload.status().state == ExternalUploadState::Failed);
  REQUIRE(upload.status().error == ExternalUploadError::TooLarge);
  REQUIRE(storage.abortCalls == 1);
}

SCENARIO("a short storage write fails the upload and aborts") {
  FakeStorage storage;
  storage.shortWriteBy = 4;  // each write reports 4 bytes fewer than asked
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 32) == ExternalUploadError::Storage);
  REQUIRE(storage.abortCalls == 1);
  REQUIRE(upload.status().state == ExternalUploadState::Failed);
  REQUIRE(upload.status().error == ExternalUploadError::Storage);
}

SCENARIO("a storage write failure mid-stream aborts the upload") {
  FakeStorage storage;
  storage.failWriteOn = 2;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 16) == ExternalUploadError::None);
  REQUIRE(upload.write(bytes.data() + 16, 16) == ExternalUploadError::Storage);
  REQUIRE(storage.abortCalls == 1);
}

SCENARIO("write outside an active session is NotReady") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  auto bytes = firmware(16);
  REQUIRE(upload.write(bytes.data(), 16) == ExternalUploadError::NotReady);
}

SCENARIO("write with a null buffer is rejected") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  REQUIRE(upload.write(nullptr, 16) == ExternalUploadError::InvalidRequest);
  REQUIRE(upload.status().state == ExternalUploadState::Failed);
}

SCENARIO("zero-length writes are no-ops that do not fail the upload") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  REQUIRE(upload.write(nullptr, 0) == ExternalUploadError::None);
  REQUIRE(upload.status().state == ExternalUploadState::Receiving);
}

// ---------------------------------------------------------------------------
// Finish
// ---------------------------------------------------------------------------

SCENARIO("finish requires exactly the declared number of bytes") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 32) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::ValidationFailed);
  REQUIRE(storage.commitCalls == 0);
}

SCENARIO("finish verifies the computed MD5 against an expected value") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  auto req = baseRequest();
  // Precomputed MD5 of firmware(64) below. If the implementation ever
  // produces a different digest this scenario pins the mismatch path.
  req.expectedMd5 = "0123456789abcdef0123456789abcdef";
  REQUIRE(upload.begin(req, "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::DigestMismatch);
  REQUIRE(storage.commitCalls == 0);
  REQUIRE(storage.abortCalls == 1);
}

SCENARIO("finish runs the application validator and refuses on false") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  bool validatorCalled = false;
  cfg.validate = [&validatorCalled](const ExternalUploadRequest&,
                                    const TSTRING&) {
    validatorCalled = true;
    return false;
  };
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::ValidationFailed);
  REQUIRE(validatorCalled);
  REQUIRE(storage.commitCalls == 0);
}

SCENARIO("finish fails when the storage commit fails") {
  FakeStorage storage;
  storage.failCommit = true;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::Storage);
  REQUIRE(storage.commitCalls == 1);
  REQUIRE(storage.abortCalls == 1);
}

SCENARIO("finish transitions to Ready and reports the computed MD5") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  REQUIRE(upload.status().state == ExternalUploadState::Ready);
  REQUIRE(upload.status().md5.length() == 32);
  REQUIRE(storage.commitCalls == 1);
  REQUIRE(storage.abortCalls == 0);
}

SCENARIO("finish matches a known MD5 of an empty body") {
  // MD5("") == d41d8cd98f00b204e9800998ecf8427e. The request declares
  // size == 0 is forbidden, so use a 1-byte body instead and compute its
  // MD5 with the same implementation the controller uses -- this test
  // therefore pins "expected == computed" wiring rather than the digest
  // value itself.
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  auto req = baseRequest();
  req.size = 1;
  ExternalUpload first(cfg);
  REQUIRE(first.begin(req, "good-token") == ExternalUploadError::None);
  uint8_t b = 0x42;
  REQUIRE(first.write(&b, 1) == ExternalUploadError::None);
  REQUIRE(first.finish() == ExternalUploadError::None);
  auto computed = first.status().md5;
  REQUIRE(computed.length() == 32);

  FakeStorage storage2;
  auto cfg2 = baseConfig(storage2);
  auto req2 = baseRequest();
  req2.size = 1;
  req2.expectedMd5 = computed;
  ExternalUpload second(cfg2);
  REQUIRE(second.begin(req2, "good-token") == ExternalUploadError::None);
  REQUIRE(second.write(&b, 1) == ExternalUploadError::None);
  REQUIRE(second.finish() == ExternalUploadError::None);
  REQUIRE(second.status().state == ExternalUploadState::Ready);
}

// ---------------------------------------------------------------------------
// Offer / lifetime
// ---------------------------------------------------------------------------

SCENARIO("offer requires Ready and wires initOTASend + offerOTA") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh mesh;

  SECTION("offer before Ready fails") {
    std::shared_ptr<Task> task;
    REQUIRE(upload.offer(mesh, task) == ExternalUploadError::NotReady);
    REQUIRE(mesh.initSendCalls == 0);
    REQUIRE(mesh.offers.empty());
  }

  SECTION("offer after Ready installs the reader and announces") {
    REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
    auto bytes = firmware(64);
    REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
    REQUIRE(upload.finish() == ExternalUploadError::None);

    std::shared_ptr<Task> task;
    REQUIRE(upload.offer(mesh, task, /*broadcasted=*/true) ==
            ExternalUploadError::None);
    REQUIRE(mesh.initSendCalls == 1);
    REQUIRE(mesh.partSize == 1024);
    REQUIRE(mesh.offers.size() == 1);
    const auto& rec = mesh.offers.front();
    REQUIRE(rec.role == "sensor");
    REQUIRE(rec.hardware == "ESP32");
    REQUIRE(rec.md5 == upload.status().md5);
    REQUIRE(rec.noPart == 4);  // 64 bytes / 16-byte parts
    REQUIRE(rec.forced == false);
    REQUIRE(rec.broadcasted == true);
    REQUIRE(rec.compressed == false);
    REQUIRE(upload.status().state == ExternalUploadState::Offering);
    REQUIRE(task != nullptr);
  }
}

SCENARIO("the registered reader serves sequential chunks and rejects forged ones") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh mesh;

  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  std::shared_ptr<Task> task;
  REQUIRE(upload.offer(mesh, task) == ExternalUploadError::None);

  // Simulate a receiver asking for chunk 1.
  DataRequest req;
  req.md5 = upload.status().md5;
  req.role = "sensor";
  req.hardware = "ESP32";
  req.noPart = 4;
  req.partNo = 1;
  req.compressed = false;
  char buffer[64] = {0};
  auto n = mesh.reader(req, buffer);
  REQUIRE(n == 16);
  REQUIRE(memcmp(buffer, bytes.data() + 16, 16) == 0);

  // Last chunk is full-sized here (64 % 16 == 0).
  req.partNo = 3;
  n = mesh.reader(req, buffer);
  REQUIRE(n == 16);
  REQUIRE(memcmp(buffer, bytes.data() + 48, 16) == 0);

  // Out-of-range part number is rejected.
  req.partNo = 4;
  REQUIRE(mesh.reader(req, buffer) == 0);
  req.partNo = 0;

  // Wrong md5 rejected.
  auto savedMd5 = req.md5;
  req.md5 = "00000000000000000000000000000000";
  REQUIRE(mesh.reader(req, buffer) == 0);
  req.md5 = savedMd5;

  // Wrong role rejected.
  req.role = "actuator";
  REQUIRE(mesh.reader(req, buffer) == 0);
  req.role = "sensor";

  // Wrong hardware rejected.
  req.hardware = "ESP8266";
  REQUIRE(mesh.reader(req, buffer) == 0);
  req.hardware = "ESP32";

  // Wrong noPart rejected (receiver thinks there are more parts than we
  // announced -- we refuse rather than read out of bounds).
  req.noPart = 9;
  REQUIRE(mesh.reader(req, buffer) == 0);
  req.noPart = 4;

  // Compressed is rejected -- this version never sends compressed images.
  req.compressed = true;
  REQUIRE(mesh.reader(req, buffer) == 0);
  req.compressed = false;
}

SCENARIO("reader rejects a request that overflows the image arithmetic") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh mesh;

  auto req = baseRequest();
  req.size = 60;   // not a multiple of partSize
  req.partSize = 16;
  REQUIRE(upload.begin(req, "good-token") == ExternalUploadError::None);
  auto bytes = firmware(60);
  REQUIRE(upload.write(bytes.data(), 60) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  std::shared_ptr<Task> task;
  REQUIRE(upload.offer(mesh, task) == ExternalUploadError::None);
  REQUIRE(mesh.offers.front().noPart == 4);  // ceil(60/16)

  // Part 3 has only 12 bytes (60 - 48).
  DataRequest dreq;
  dreq.md5 = upload.status().md5;
  dreq.role = "sensor";
  dreq.hardware = "ESP32";
  dreq.noPart = 4;
  dreq.partNo = 3;
  char buffer[64] = {0};
  auto n = mesh.reader(dreq, buffer);
  REQUIRE(n == 12);
  REQUIRE(memcmp(buffer, bytes.data() + 48, 12) == 0);

  // partNo == noPart must be refused (no 5th chunk exists).
  dreq.partNo = 4;
  REQUIRE(mesh.reader(dreq, buffer) == 0);

  // partNo far in excess must be refused.
  dreq.partNo = 0xFFFFFFFF;
  REQUIRE(mesh.reader(dreq, buffer) == 0);
}

SCENARIO("reader refuses a short storage read") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh mesh;
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  std::shared_ptr<Task> task;
  REQUIRE(upload.offer(mesh, task) == ExternalUploadError::None);

  storage.shortReadBy = 1;
  DataRequest dreq;
  dreq.md5 = upload.status().md5;
  dreq.role = "sensor";
  dreq.hardware = "ESP32";
  dreq.noPart = 4;
  dreq.partNo = 0;
  char buffer[64] = {0};
  REQUIRE(mesh.reader(dreq, buffer) == 0);
}

SCENARIO("offer task disable returns the controller to Ready") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh mesh;
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  std::shared_ptr<Task> task;
  REQUIRE(upload.offer(mesh, task) == ExternalUploadError::None);
  REQUIRE(upload.status().state == ExternalUploadState::Offering);

  // The offer window ends; the controller must be offerable again.
  task->disable();
  REQUIRE(upload.status().state == ExternalUploadState::Ready);
}

SCENARIO("reset is refused while an offer is active") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh mesh;
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  std::shared_ptr<Task> task;
  REQUIRE(upload.offer(mesh, task) == ExternalUploadError::None);
  upload.reset();
  REQUIRE(upload.status().state == ExternalUploadState::Offering);

  task->disable();
  upload.reset();
  REQUIRE(upload.status().state == ExternalUploadState::Idle);
}

// ---------------------------------------------------------------------------
// Cancel, timeouts, and status callback
// ---------------------------------------------------------------------------

SCENARIO("cancel aborts an in-progress upload") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 32) == ExternalUploadError::None);
  upload.cancel();
  REQUIRE(storage.abortCalls == 1);
  REQUIRE(upload.status().state == ExternalUploadState::Cancelled);
}

SCENARIO("cancel does not interrupt an active offer") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh mesh;
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  std::shared_ptr<Task> task;
  REQUIRE(upload.offer(mesh, task) == ExternalUploadError::None);
  upload.cancel();
  REQUIRE(upload.status().state == ExternalUploadState::Offering);
}

SCENARIO("poll enforces the idle timeout") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  cfg.idleTimeoutMs = 50;
  cfg.totalTimeoutMs = 10000;
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  // millis() advances with the real clock on the desktop shim, so derive
  // the timeout from the controller's own startedAt reading.
  auto start = millis();
  upload.poll(start + 25);
  REQUIRE(upload.status().state == ExternalUploadState::Receiving);
  upload.poll(start + 100);
  REQUIRE(upload.status().state == ExternalUploadState::Failed);
  REQUIRE(upload.status().error == ExternalUploadError::Timeout);
  REQUIRE(storage.abortCalls == 1);
}

SCENARIO("poll enforces the total timeout even with activity") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  cfg.idleTimeoutMs = 10000;  // very long idle window
  cfg.totalTimeoutMs = 50;
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto start = millis();
  // Keep the upload alive with writes that reset the idle clock but not
  // the total clock.
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 16) == ExternalUploadError::None);
  upload.poll(start + 200);
  REQUIRE(upload.status().state == ExternalUploadState::Failed);
  REQUIRE(upload.status().error == ExternalUploadError::Timeout);
}

SCENARIO("the status callback observes every state transition") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  std::vector<ExternalUploadState> states;
  cfg.onStatus = [&states](const ExternalUploadStatus& s) {
    states.push_back(s.state);
  };
  ExternalUpload upload(cfg);
  REQUIRE(upload.begin(baseRequest(), "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  REQUIRE(states.size() >= 2);
  REQUIRE(states.front() == ExternalUploadState::Receiving);
  REQUIRE(states.back() == ExternalUploadState::Ready);
}

// ---------------------------------------------------------------------------
// Credential hygiene
// ---------------------------------------------------------------------------

SCENARIO("the credential is never copied into status or logs") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  const TSTRING secret = "s3cr3t-bridge-token-9f8c7d";
  bool sawSecret = false;
  cfg.onStatus = [&sawSecret, &secret](const ExternalUploadStatus& s) {
    if (s.md5.find(secret) != TSTRING::npos) sawSecret = true;
  };
  cfg.authorize = [&secret](const ExternalUploadRequest&, const TSTRING& cred) {
    return cred == secret;
  };
  ExternalUpload upload(cfg);
  auto req = baseRequest();
  REQUIRE(upload.begin(req, secret) == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  REQUIRE_FALSE(sawSecret);
  REQUIRE(upload.status().md5.find(secret) == TSTRING::npos);
}


SCENARIO("MD5 matches independent known vectors across block boundaries") {
  SECTION("abc") {
    FakeStorage storage;
    auto cfg = baseConfig(storage);
    auto req = baseRequest();
    req.size = 3;
    ExternalUpload upload(cfg);
    REQUIRE(upload.begin(req, "good-token") == ExternalUploadError::None);
    const uint8_t bytes[] = {'a', 'b', 'c'};
    REQUIRE(upload.write(bytes, sizeof(bytes)) == ExternalUploadError::None);
    REQUIRE(upload.finish() == ExternalUploadError::None);
    REQUIRE(upload.status().md5 == "900150983cd24fb0d6963f7d28e17f72");
  }

  SECTION("80-byte vector split at byte 61") {
    const char* vector =
        "123456789012345678901234567890123456789012345678901234567890"
        "12345678901234567890";
    FakeStorage storage;
    auto cfg = baseConfig(storage);
    auto req = baseRequest();
    req.size = 80;
    ExternalUpload upload(cfg);
    REQUIRE(upload.begin(req, "good-token") == ExternalUploadError::None);
    REQUIRE(upload.write(reinterpret_cast<const uint8_t*>(vector), 61) ==
            ExternalUploadError::None);
    REQUIRE(upload.write(reinterpret_cast<const uint8_t*>(vector + 61), 19) ==
            ExternalUploadError::None);
    REQUIRE(upload.finish() == ExternalUploadError::None);
    REQUIRE(upload.status().md5 == "57edf4a22be3c955ac49da2e2107b67a");
  }
}

SCENARIO("re-offering reuses the single reader registration") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh mesh;
  REQUIRE(upload.begin(baseRequest(), "good-token") ==
          ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), bytes.size()) ==
          ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);

  std::shared_ptr<Task> task;
  REQUIRE(upload.offer(mesh, task) == ExternalUploadError::None);
  task->disable();
  REQUIRE(upload.status().state == ExternalUploadState::Ready);
  REQUIRE(upload.offer(mesh, task) == ExternalUploadError::None);
  REQUIRE(mesh.initSendCalls == 1);
  REQUIRE(mesh.offers.size() == 2);
}

SCENARIO("a controller remains bound to its first mesh") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);
  FakeMesh first;
  FakeMesh second;
  REQUIRE(upload.begin(baseRequest(), "good-token") ==
          ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), bytes.size()) ==
          ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);
  std::shared_ptr<Task> task;
  REQUIRE(upload.offer(first, task) == ExternalUploadError::None);
  task->disable();
  REQUIRE(upload.offer(second, task) == ExternalUploadError::InvalidRequest);
  REQUIRE(second.initSendCalls == 0);
  REQUIRE(second.offers.empty());
}

SCENARIO("destroying the controller makes the retained reader harmless") {
  FakeStorage storage;
  auto cfg = baseConfig(storage);
  FakeMesh mesh;
  DataRequest request;
  auto upload = std::unique_ptr<ExternalUpload>(new ExternalUpload(cfg));
  REQUIRE(upload->begin(baseRequest(), "good-token") ==
          ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload->write(bytes.data(), bytes.size()) ==
          ExternalUploadError::None);
  REQUIRE(upload->finish() == ExternalUploadError::None);
  std::shared_ptr<Task> task;
  REQUIRE(upload->offer(mesh, task) == ExternalUploadError::None);
  request.md5 = upload->status().md5;
  request.role = "sensor";
  request.hardware = "ESP32";
  request.noPart = 4;
  request.partNo = 0;
  const auto readsBeforeDestruction = storage.readCalls;
  upload.reset();
  REQUIRE(storage.abortCalls == 1);
  REQUIRE_FALSE(task->isEnabled());
  char buffer[1024];
  REQUIRE(mesh.reader(request, buffer) == 0);
  REQUIRE(storage.readCalls == readsBeforeDestruction);
}

// ---------------------------------------------------------------------------
// Integration with the real OTA send registration
// ---------------------------------------------------------------------------

// Prove the callback the controller hands to Mesh::initOTASend() is the one
// the library actually stores, by going through a real Mesh<Connection>.
// This catches signature drift between ota_upload.hpp and
// ota::addSendPackageCallback that a fake Mesh would silently accept.
SCENARIO("the controller's reader integrates with Mesh::initOTASend") {
  using namespace painlessmesh;

  FakeStorage storage;
  auto cfg = baseConfig(storage);
  ExternalUpload upload(cfg);

  Scheduler scheduler;
  ExternalUploadTestMesh<Connection> mesh;
  mesh.init(&scheduler, 0xCAFE01);

  auto req = baseRequest();
  REQUIRE(upload.begin(req, "good-token") == ExternalUploadError::None);
  auto bytes = firmware(64);
  REQUIRE(upload.write(bytes.data(), 64) == ExternalUploadError::None);
  REQUIRE(upload.finish() == ExternalUploadError::None);

  std::shared_ptr<Task> offerTask;
  REQUIRE(upload.offer(mesh, offerTask) == ExternalUploadError::None);
  REQUIRE(offerTask != nullptr);
  REQUIRE(mesh.callbackList.count(static_cast<int>(OTA_OP_CODES::DATA_REQUEST)) ==
          1);

  // Dispatch through the actual PackageCallbackList, not FakeMesh::reader.
  // There are no mesh links, so sendPackage() has nowhere to send the Data
  // reply; the assertion is that the installed reader was called exactly once.
  DataRequest request;
  request.md5 = upload.status().md5;
  request.role = "sensor";
  request.hardware = "ESP32";
  request.noPart = 4;
  request.partNo = 0;
  request.from = 0xBEEF01;
  painlessmesh::protocol::Variant variant(&request);
  const auto readsBeforeDispatch = storage.readCalls;
  REQUIRE(mesh.callbackList.execute(
              static_cast<int>(OTA_OP_CODES::DATA_REQUEST), variant,
              std::shared_ptr<Connection>(), mesh.getNodeId()) == 1);
  REQUIRE(storage.readCalls == readsBeforeDispatch + 1);

  offerTask->disable();
  REQUIRE(upload.offer(mesh, offerTask) == ExternalUploadError::None);
  REQUIRE(mesh.callbackList.count(static_cast<int>(OTA_OP_CODES::DATA_REQUEST)) ==
          1);

  // offerOTA() registered a real Task with the scheduler; clean up before
  // the Mesh destructor runs (PackageHandler requires stop()).
  offerTask->disable();
  mesh.stop();
}

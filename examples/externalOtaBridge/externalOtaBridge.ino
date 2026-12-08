// externalOtaBridge: accept firmware over the bridge's own AP interface,
// stage it in application-owned LittleFS storage, and offer it to other mesh
// nodes. OTA wire types 10 (Announce), 11 (DataRequest), and 12 (Data) stay
// unchanged. This example does not update the bridge itself.
//
// Security: replace the placeholder token with a provisioned secret; the
// placeholder is deliberately rejected. HTTP has no transport encryption, so
// do not expose this listener to the Internet. MD5 detects transfer
// corruption; it is not a firmware signature or proof of publisher identity.

#include "painlessMesh.h"
#include <FS.h>
#include <LittleFS.h>

#if defined(ESP32)
#include <WebServer.h>
using HttpServer = WebServer;
#elif defined(ESP8266)
#include <ESP8266WebServer.h>
using HttpServer = ESP8266WebServer;
#else
#error "externalOtaBridge supports ESP32 and ESP8266"
#endif

#ifndef PAINLESSMESH_HAS_EXTERNAL_OTA_UPLOAD
#error "Build every translation unit with -DPAINLESSMESH_ENABLE_EXTERNAL_OTA_UPLOAD"
#endif

#define MESH_PREFIX "whateverYouLike"
#define MESH_PASSWORD "somethingSneaky"
#define MESH_PORT 5555

using painlessmesh::plugin::ota::ExternalUpload;
using painlessmesh::plugin::ota::ExternalUploadError;
using painlessmesh::plugin::ota::ExternalUploadRequest;
using painlessmesh::plugin::ota::ExternalUploadState;

// Placeholder only. Provision a real secret outside the sketch before use.
static const char* kUploadBearerToken = "REPLACE_ME_BEFORE_DEPLOYING";
static const size_t kMaxImageBytes = 2 * 1024 * 1024;
static const char* kStagingPath = "/ota_staging.bin";

Scheduler userScheduler;
painlessMesh mesh;
static HttpServer* httpServer = nullptr;
static bool initialized = false;
static fs::File stagingFile;
static ExternalUploadRequest httpRequest;
static bool httpUploadFailed = false;
static ExternalUploadError httpUploadError = ExternalUploadError::None;
static std::shared_ptr<Task> offerTask;

static bool storageBegin(const ExternalUploadRequest&) {
  if (stagingFile) stagingFile.close();
  stagingFile = LittleFS.open(kStagingPath, "w");
  return static_cast<bool>(stagingFile);
}

static size_t storageWrite(size_t offset, const uint8_t* data, size_t length) {
  // The controller supplies consecutive chunks. Let the filesystem buffer
  // these writes instead of seeking (and flushing stdio) before each chunk.
  if (!stagingFile || stagingFile.position() != offset) return 0;
  return stagingFile.write(data, length);
}

static size_t storageRead(size_t offset, uint8_t* data, size_t length) {
  if (!stagingFile || !stagingFile.seek(offset, SeekSet)) return 0;
  return stagingFile.read(data, length);
}

static bool storageCommit() {
  if (!stagingFile) return false;
  stagingFile.close();
  stagingFile = LittleFS.open(kStagingPath, "r");
  return stagingFile && stagingFile.size() == httpRequest.size;
}

static void storageAbort() {
  if (stagingFile) {
    stagingFile.close();
    stagingFile = fs::File();
  }
  LittleFS.remove(kStagingPath);
}

static bool authorizeUpload(const ExternalUploadRequest& request,
                            const TSTRING& credential) {
  // Fail closed until the application provisions a real credential.
  if (credential.length() == 0 ||
      credential == "REPLACE_ME_BEFORE_DEPLOYING" ||
      TSTRING(kUploadBearerToken) == "REPLACE_ME_BEFORE_DEPLOYING")
    return false;
  if (credential != kUploadBearerToken) return false;
  if (request.size == 0 || request.size > kMaxImageBytes) return false;
  return request.role == "sensor" || request.role == "actuator";
}

static ExternalUpload::Config makeConfig() {
  ExternalUpload::Config cfg;
  cfg.storage.begin = storageBegin;
  cfg.storage.write = storageWrite;
  cfg.storage.read = storageRead;
  cfg.storage.commit = storageCommit;
  cfg.storage.abort = storageAbort;
  cfg.authorize = authorizeUpload;
  // Add image-header, signature, and target-partition validation here when
  // required by the application. No validation callback is an allow-all
  // substitute for publisher authentication.
  cfg.validate = [](const ExternalUploadRequest&, const TSTRING&) {
    return true;
  };
  cfg.maxImageSize = kMaxImageBytes;
  cfg.idleTimeoutMs = 30000;
  cfg.totalTimeoutMs = 10 * 60000;
  cfg.onStatus = [](const painlessmesh::plugin::ota::ExternalUploadStatus& s) {
    // Status contains only the computed digest and counters, never a token.
    Serial.printf("[ota-upload] state=%u error=%u bytes=%lu/%lu md5=%s\n",
                  static_cast<unsigned>(s.state),
                  static_cast<unsigned>(s.error),
                  static_cast<unsigned long>(s.bytesReceived),
                  static_cast<unsigned long>(s.bytesTotal), s.md5.c_str());
  };
  return cfg;
}

// File scope keeps the controller and its callbacks alive for the mesh OTA
// reader and every offer task. Use only one controller per mesh sender.
static ExternalUpload uploader(makeConfig());

static void handleUpload() {
  HTTPUpload& upload = httpServer->upload();

  if (upload.status == UPLOAD_FILE_START) {
    httpUploadFailed = false;
    httpUploadError = ExternalUploadError::None;
    httpRequest = ExternalUploadRequest();
    httpRequest.role = httpServer->header("X-OTA-Role").c_str();
    httpRequest.hardware = httpServer->header("X-OTA-Hardware").c_str();
    httpRequest.size =
        static_cast<size_t>(httpServer->header("X-OTA-Size").toInt());
    httpRequest.partSize =
        static_cast<size_t>(httpServer->header("X-OTA-Part-Size").toInt());
    if (httpRequest.partSize == 0) httpRequest.partSize = 1024;
    httpRequest.forced = httpServer->header("X-OTA-Forced") == "1";
    httpRequest.expectedMd5 = httpServer->header("X-OTA-MD5").c_str();

    TSTRING credential = httpServer->header("Authorization").c_str();
    if (credential.indexOf("Bearer ") == 0) credential.remove(0, 7);
    httpUploadError = uploader.begin(httpRequest, credential);
    httpUploadFailed = httpUploadError != ExternalUploadError::None;
    return;
  }

  if (upload.status == UPLOAD_FILE_WRITE) {
    if (httpUploadFailed) return;
    // handleClient() parses the whole multipart request before returning to
    // loop(). Service mesh timers and the upload deadline between chunks.
    mesh.update();
    uploader.poll(millis());
    if (uploader.status().state == ExternalUploadState::Failed) {
      httpUploadFailed = true;
      httpUploadError = uploader.status().error;
      return;
    }
    const size_t before = uploader.status().bytesReceived;
    httpUploadError = uploader.write(upload.buf, upload.currentSize);
    httpUploadFailed = httpUploadError != ExternalUploadError::None;
    const size_t received = uploader.status().bytesReceived;
    if (!httpUploadFailed && (before == 0 || before / 65536 != received / 65536)) {
      Serial.printf("[ota-upload] staged=%lu/%lu timeMs=%lu\n",
                    static_cast<unsigned long>(received),
                    static_cast<unsigned long>(httpRequest.size),
                    static_cast<unsigned long>(millis()));
    }
    return;
  }

  if (upload.status == UPLOAD_FILE_END) {
    if (!httpUploadFailed) {
      httpUploadError = uploader.finish();
      httpUploadFailed = httpUploadError != ExternalUploadError::None;
    }
    return;
  }

  if (upload.status == UPLOAD_FILE_ABORTED) {
    uploader.cancel();
    httpUploadFailed = true;
    httpUploadError = ExternalUploadError::NotReady;
  }
}

static void handleUploadResult() {
  if (httpUploadFailed) {
    const int code = httpUploadError == ExternalUploadError::Unauthorized ? 403
                     : httpUploadError == ExternalUploadError::Storage   ? 507
                                                                          : 400;
    httpServer->send(code, "application/json",
                     "{\"error\":" +
                         String(static_cast<unsigned>(httpUploadError)) + "}");
    return;
  }
  if (uploader.status().state != ExternalUploadState::Ready) {
    httpServer->send(409, "application/json", "{\"error\":\"not ready\"}");
    return;
  }
  httpServer->send(200, "application/json",
                   "{\"status\":\"ready\",\"md5\":\"" +
                       String(uploader.status().md5.c_str()) + "\"}");
}

static void handleStatus() {
  const auto& s = uploader.status();
  httpServer->send(200, "application/json",
                   "{\"state\":" + String(static_cast<unsigned>(s.state)) +
                       ",\"error\":" + String(static_cast<unsigned>(s.error)) +
                       ",\"bytesReceived\":" +
                       String(static_cast<unsigned long>(s.bytesReceived)) +
                       ",\"bytesTotal\":" +
                       String(static_cast<unsigned long>(s.bytesTotal)) +
                       ",\"md5\":\"" + String(s.md5.c_str()) + "\"}");
}

void setup() {
  Serial.begin(115200);
  delay(1000);
#if defined(ESP32)
  const bool mounted = LittleFS.begin(true);
#else
  const bool mounted = LittleFS.begin();
#endif
  if (!mounted) {
    Serial.println("[externalOtaBridge] LittleFS mount failed");
    return;
  }

  mesh.setDebugMsgTypes(ERROR | STARTUP | CONNECTION);
  mesh.init(MESH_PREFIX, MESH_PASSWORD, &userScheduler, MESH_PORT);
  mesh.setRoot(true);

  // Bind specifically to the AP address, not INADDR_ANY/router interfaces.
  httpServer = new HttpServer(WiFi.softAPIP(), 80);
  if (!httpServer) {
    Serial.println("[externalOtaBridge] HTTP allocation failed");
    return;
  }
  static const char* headerKeys[] = {"Authorization", "X-OTA-Role",
                                     "X-OTA-Hardware", "X-OTA-Size",
                                     "X-OTA-Part-Size", "X-OTA-Forced",
                                     "X-OTA-MD5"};
  httpServer->collectHeaders(headerKeys,
                             sizeof(headerKeys) / sizeof(headerKeys[0]));
  httpServer->on("/upload", HTTP_POST, handleUploadResult, handleUpload);
  httpServer->on("/status", HTTP_GET, handleStatus);
  httpServer->begin();
  initialized = true;
  Serial.print("[externalOtaBridge] AP-only upload endpoint: http://");
  Serial.print(WiFi.softAPIP());
  Serial.println("/upload");
}

void loop() {
  if (!initialized) return;
  mesh.update();
  httpServer->handleClient();
  uploader.poll(millis());

  // Offering means the announcement window is active, not that every node
  // has finished. Re-offer the same staged image after the existing task ends.
  if (uploader.status().state == ExternalUploadState::Ready && !offerTask) {
    const auto error = uploader.offer(mesh, offerTask, false);
    if (error != ExternalUploadError::None)
      Serial.printf("[externalOtaBridge] offer failed: %u\n",
                    static_cast<unsigned>(error));
  }
  if (offerTask && !offerTask->isEnabled()) offerTask.reset();
}

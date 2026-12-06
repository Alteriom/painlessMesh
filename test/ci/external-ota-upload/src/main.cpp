// Regression fixture for the external OTA upload build guards. The same
// source is compiled enabled, disabled, and with OTA itself disabled.
#include "painlessMesh.h"

// The feature header exposes no API when external upload or OTA is disabled.
#if defined(PAINLESSMESH_ENABLE_EXTERNAL_OTA_UPLOAD) && \
    !defined(PAINLESSMESH_DISABLE_OTA)
#include "painlessmesh/ota_upload.hpp"
#endif

#define MESH_PREFIX "whateverYouLike"
#define MESH_PASSWORD "somethingSneaky"
#define MESH_PORT 5555

Scheduler userScheduler;
painlessMesh mesh;

#if defined(PAINLESSMESH_ENABLE_EXTERNAL_OTA_UPLOAD) && \
    !defined(PAINLESSMESH_DISABLE_OTA)
#ifndef PAINLESSMESH_HAS_EXTERNAL_OTA_UPLOAD
#error "The enabled external OTA upload controller was not exposed"
#endif

static painlessmesh::plugin::ota::ExternalUpload::Config makeConfig() {
  painlessmesh::plugin::ota::ExternalUpload::Config cfg;
  cfg.storage.begin = [](const painlessmesh::plugin::ota::
                             ExternalUploadRequest&) { return true; };
  cfg.storage.write = [](size_t, const uint8_t*, size_t len) { return len; };
  cfg.storage.read = [](size_t, uint8_t*, size_t) { return (size_t)0; };
  cfg.storage.commit = []() { return true; };
  cfg.storage.abort = []() {};
  cfg.authorize = [](const painlessmesh::plugin::ota::ExternalUploadRequest&,
                     const TSTRING&) { return true; };
  cfg.maxImageSize = 1024 * 1024;
  cfg.idleTimeoutMs = 30000;
  cfg.totalTimeoutMs = 600000;
  return cfg;
}

static painlessmesh::plugin::ota::ExternalUpload uploader(makeConfig());
#else
#ifdef PAINLESSMESH_HAS_EXTERNAL_OTA_UPLOAD
#error "External OTA upload must be excluded from this build"
#endif
#endif

void setup() {
  Serial.begin(115200);
  mesh.setDebugMsgTypes(ERROR | STARTUP);
  mesh.init(MESH_PREFIX, MESH_PASSWORD, &userScheduler, MESH_PORT);
}

void loop() { mesh.update(); }

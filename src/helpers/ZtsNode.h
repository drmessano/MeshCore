#pragma once

// Glue between the platform-independent zts::TimeSync and a MeshCore node (repeater, room server, sensor).
// Owns the TimeSync, implements zts::Host on top of Mesh/Radio/RTC/Identity/SHA256/FILESYSTEM, and
// provides the `zts ...` CLI. Companion radios do not use this: they have no text CLI.

#include <Arduino.h>
#include <Mesh.h>
#include <helpers/IdentityStore.h>     // FILESYSTEM
#include <helpers/SensorManager.h>
#include <helpers/ZeroHopTimeSync.h>

class ZtsNode : public zts::Host {
  mesh::Mesh& _mesh;
  mesh::Radio& _radio;
  SensorManager& _sensors;
  FILESYSTEM* _fs;
  zts::TimeSync _ts;

public:
  ZtsNode(mesh::Mesh& mesh, mesh::Radio& radio, SensorManager& sensors)
    : _mesh(mesh), _radio(radio), _sensors(sensors), _fs(NULL), _ts(*this) { }

  void begin(FILESYSTEM* fs) { _fs = fs; _ts.begin(); }
  void loop() { _ts.loop(); }

  zts::TimeSync& sync() { return _ts; }

  // ---- hooks for the node's Mesh subclass ----
  // call from onRawDataRecv(pkt)
  void onRawDataRecv(mesh::Packet* pkt) {
    _ts.onRawReceived(pkt->payload, pkt->payload_len, (uint32_t)_mesh.getLastRxMillis(), pkt->getRawLength());
  }
  // call from the Dispatcher's onPreSend()
  mesh::PreSendAction onPreSend(mesh::Packet* pkt, uint32_t& defer_ms);
  // call from the Dispatcher's onPreSendAborted()
  void onPreSendAborted(mesh::Packet* pkt) { _ts.onTxAborted(); }

  // handles everything after the word "zts"; always returns true (reply is filled in)
  bool handleCommand(const char* args, char* reply);

  // ---- zts::Host ----
  uint32_t millis() override { return ::millis(); }
  uint32_t rtcGet() override { return _mesh.getRTCClock()->getCurrentTime(); }
  void rtcSet(uint32_t s) override { _mesh.getRTCClock()->setCurrentTime(s); }
  const uint8_t* selfPubKey() override { return _mesh.self_id.pub_key; }
  void sign(uint8_t sig[zts::SIG_LEN], const uint8_t* msg, size_t len) override { _mesh.self_id.sign(sig, msg, len); }
  bool verify(const uint8_t pub[zts::PUBKEY_LEN], const uint8_t sig[zts::SIG_LEN], const uint8_t* msg, size_t len) override;
  void sha256Trunc8(const uint8_t* msg, size_t len, uint8_t out[8]) override;
  uint32_t airtimeMs(size_t wire_len) override { return _radio.getEstAirtimeFor((int)wire_len); }
  uint32_t random(uint32_t lo, uint32_t hi) override;
  bool queueTx(const uint8_t body[zts::BODY_LEN]) override;
  zts::Source anchorSource(zts::Source configured) override;
  size_t loadState(uint8_t* buf, size_t cap) override;
  void saveState(const uint8_t* buf, size_t len) override;
};

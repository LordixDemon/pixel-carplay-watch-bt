/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "hal/hci_backend.h"

namespace bluetooth::hal {

// In-ROM HCI Connection-Handle Multiplexer allowing an authorized secondary LE client
// to share the built-in Bluetooth controller concurrently with Android Bluetooth
// (A2DP, HFP, PBAP, MAP, iAP2, BLE) without disabling Bluetooth or losing any profiles.
//
// Gated via ro.bluetooth.hci_mux=true and caller access controls in
// BluetoothSocketManagerBinder.
class HciBackendMux : public HciBackend,
                      public std::enable_shared_from_this<HciBackendMux> {
public:
  // Wraps |real_backend| and marks whether the multiplexer should register as the active global
  // instance once OnRealInitComplete() runs.
  static std::shared_ptr<HciBackendMux> Wrap(std::shared_ptr<HciBackend> real_backend,
                                             bool register_as_active = true);

  // Opens an AF_LOCAL SOCK_STREAM socketpair carrying standard Bluetooth HCI H4 frames
  // ([0x01 CMD, 0x02 ACL] client->mux; [0x04 EVT, 0x02 ACL] mux->client) attached to the
  // currently active multiplexer instance. Returns true and populates *out_fd on success.
  static bool OpenActiveClientFd(int* out_fd);

  // Disconnects any attached Watch client on the active multiplexer and cleans up Watch HCI state
  // (used on adapter shutdown or explicit client teardown).
  static void CloseActiveClient();

  explicit HciBackendMux(std::shared_ptr<HciBackend> real_backend);
  ~HciBackendMux() override;

  HciBackendMux(const HciBackendMux&) = delete;
  HciBackendMux& operator=(const HciBackendMux&) = delete;

  // Explicitly tears down the multiplexer while |this| is still alive (must be called before
  // dropping the owning HciBackend reference on BT-OFF). Idempotent.
  void Shutdown();

  // Opens a client H4 stream FD directly on this instance (also used by host unit tests).
  bool OpenClientFd(int* out_fd);

  // Disconnects any attached Watch client on this instance and triggers Watch state cleanup.
  void CloseClient();

  // HciBackend interface (used by Stock Android Bluetooth / HciHalImpl).
  void initialize(std::shared_ptr<HciBackendCallbacks> callbacks) override;
  void sendHciCommand(const std::vector<uint8_t>& command) override;
  void sendAclData(const std::vector<uint8_t>& packet) override;
  void sendScoData(const std::vector<uint8_t>& packet) override;
  void sendIsoData(const std::vector<uint8_t>& packet) override;

private:
  class CallbackBridge;

  enum class CmdOwner {
    kNone,
    kInternal,
    kStock,
    kWatch,
  };

  enum class InternalTag {
    kNone,
    kPauseScanForCmd,
    kResumeScanAfterCmd,
    kCancelStockConnForWatch,
    kPauseScanForWatchConnect,
    kSetWatchRandomAddr,
    kRestoreStockRandomAddr,
    kRestoreStockScanParams,
    kRestoreScanAfterWatchConnect,
    kRearmStockConnect,
    kCleanupDisconnectWatch,
    kCleanupCancelWatchConnect,
  };

  struct PendingCmd {
    CmdOwner owner = CmdOwner::kNone;
    uint16_t opcode = 0;
    std::vector<uint8_t> packet;
    InternalTag tag = InternalTag::kNone;
    uint16_t target_handle = 0;
    bool intended_scan_enable = false;
    uint64_t bundle_id = 0;
    bool is_watch_origin = false;
  };

  struct RealTxItem {
    enum class Type {
      kCmd,
      kAcl,
    };
    Type type = Type::kCmd;
    std::vector<uint8_t> packet;
  };

  struct OutboundWork {
    std::vector<std::vector<uint8_t>> direct_real_cmds;
    std::vector<std::vector<uint8_t>> stock_events;
    std::vector<std::vector<uint8_t>> stock_acls;
    std::vector<std::vector<uint8_t>> stock_scos;
    std::vector<std::vector<uint8_t>> stock_isos;
    bool wake_io_thread = false;
  };

  void ExecuteOutbound(OutboundWork&& work, bool allow_direct_hal_tx);
  void DrainRealTxQueue();

  // Callbacks invoked by CallbackBridge from real_backend_.
  void OnRealInitComplete();
  void OnRealHciEvent(const std::vector<uint8_t>& packet);
  void OnRealAclData(const std::vector<uint8_t>& packet);
  void OnRealScoData(const std::vector<uint8_t>& packet);
  void OnRealIsoData(const std::vector<uint8_t>& packet);

  // Watch H4 stream I/O thread and parser.
  void StartIoThreadLocked();
  void WakeIoThread();
  void IoThreadLoop();
  bool ProcessWatchRxBytes(const uint8_t* data, size_t len);
  void HandleWatchCommand(const std::vector<uint8_t>& cmd);
  bool HandleWatchAcl(const std::vector<uint8_t>& acl);
  void OnWatchDisconnected();

  // Internal locked helpers (never invoke real_backend_ or stock_callbacks_ while holding mu_).
  void QueueRealTxLocked(RealTxItem::Type type, std::vector<uint8_t> packet, OutboundWork* work);
  void QueueWatchPacketLocked(uint8_t h4_type, const std::vector<uint8_t>& payload,
                              bool is_adv_report, OutboundWork* work);
  size_t CountWatchQueuedCmdsLocked() const;
  void ReleaseWatchAclInflightForHandleLocked(uint16_t handle);
  void EnqueueCmdLocked(PendingCmd cmd, OutboundWork* work, bool queue_async_hal_tx);
  void EnqueueCmdBundleLocked(std::vector<PendingCmd> bundle, OutboundWork* work,
                              bool queue_async_hal_tx, bool is_watch_origin = false);
  void PumpNextCmdLocked(OutboundWork* work, bool queue_async_hal_tx);
  void LaunchDeferredWatchConnectLocked(OutboundWork* work, bool queue_async_hal_tx);
  void ScheduleRestoreAfterWatchConnectLocked(OutboundWork* work, bool queue_async_hal_tx);
  void CleanupWatchStateLocked(bool notify_watch, OutboundWork* work, bool queue_async_hal_tx);
  void HandleCommandCompleteOrStatusLocked(const std::vector<uint8_t>& packet, bool is_status,
                                           OutboundWork* work);
  void HandleLeMetaEventLocked(const std::vector<uint8_t>& packet, OutboundWork* work);
  void HandleNumberOfCompletedPacketsLocked(const std::vector<uint8_t>& packet, OutboundWork* work);

  static PendingCmd MakePendingCmd(CmdOwner owner, uint16_t opcode, std::vector<uint8_t> packet,
                                   InternalTag tag = InternalTag::kNone,
                                   uint16_t target_handle = 0);
  static bool ValidateWatchExtCreateConnection(const std::vector<uint8_t>& cmd);
  static bool ValidateWatchExtScanParams(const std::vector<uint8_t>& cmd);
  static uint16_t ReadLe16(const std::vector<uint8_t>& buf, size_t offset);
  static uint8_t ComputeWatchLeReservation(uint8_t total_le_packets);
  static std::vector<uint8_t> BuildCommandComplete(uint16_t opcode, uint8_t status,
                                                   const std::vector<uint8_t>& extra_params = {});
  static std::vector<uint8_t> BuildCommandStatus(uint16_t opcode, uint8_t status);
  static std::vector<uint8_t> BuildLeSetExtScanEnable(bool enable);
  static std::vector<uint8_t> BuildLeSetRandomAddress(const std::array<uint8_t, 6>& addr);
  static std::vector<uint8_t> BuildLeCreateConnectionCancel();
  static std::vector<uint8_t> BuildDisconnect(uint16_t handle, uint8_t reason = 0x13);
  static std::vector<uint8_t> BuildSyntheticLeEnhancedConnCompleteCancel();

  std::mutex hal_tx_mu_;
  std::shared_ptr<HciBackend> real_backend_;
  std::shared_ptr<CallbackBridge> callback_bridge_;
  bool register_as_active_on_init_ = false;
  bool registered_as_active_ = false;

  std::mutex mu_;
  bool initialized_ = false;
  std::shared_ptr<HciBackendCallbacks> stock_callbacks_;

  // Outbound HAL TX queue drained strictly from io_thread_ under hal_tx_mu_ (never under mu_
  // and never synchronously from inside OnReal* HAL callbacks).
  std::deque<RealTxItem> real_tx_queue_;

  // Controller capabilities learned passively from Stock initialization.
  bool has_bd_addr_ = false;
  std::array<uint8_t, 6> bd_addr_{};
  uint16_t real_acl_pkt_len_ = 0;
  uint16_t real_acl_num_pkts_ = 0;
  uint8_t real_sco_pkt_len_ = 0;
  uint16_t real_sco_num_pkts_ = 0;
  uint16_t real_le_pkt_len_ = 0;
  uint8_t real_le_num_pkts_ = 0;
  uint8_t watch_le_num_pkts_ = 0;
  bool le_using_shared_acl_buffer_ = false;
  bool controller_uses_extended_le_ = true;

  // Serialized HCI command scheduler (strictly 1 in-flight command to real_backend_).
  CmdOwner inflight_owner_ = CmdOwner::kNone;
  uint16_t inflight_opcode_ = 0;
  InternalTag inflight_tag_ = InternalTag::kNone;
  uint16_t inflight_target_handle_ = 0;
  bool inflight_intended_scan_enable_ = false;
  uint64_t next_bundle_id_ = 1;
  uint64_t active_bundle_id_ = 0;
  std::deque<PendingCmd> cmd_queue_;

  // Random address coexistence state.
  bool stock_has_random_addr_ = false;
  bool stock_random_addr_dirty_ = false;
  std::array<uint8_t, 6> stock_random_addr_{};
  bool watch_has_random_addr_ = false;
  std::array<uint8_t, 6> watch_random_addr_{};
  bool controller_has_watch_addr_ = false;

  // LE scan coexistence state.
  bool stock_scan_enabled_ = false;
  bool watch_scan_enabled_ = false;
  bool real_scan_enabled_ = false;
  bool scan_paused_for_watch_connect_ = false;
  bool watch_modified_scan_params_ = false;
  bool stock_scan_params_dirty_ = false;
  std::vector<uint8_t> stock_last_scan_params_;
  std::vector<uint8_t> stock_last_scan_enable_;

  // LE initiator / connection handle isolation state.
  bool stock_connect_pending_ = false;
  bool stock_connect_suspended_ = false;
  bool awaiting_internal_stock_cancel_evt_ = false;
  bool stock_cancelled_during_defer_ = false;
  std::vector<uint8_t> stock_last_create_conn_cmd_;

  bool watch_connect_pending_ = false;
  bool watch_connect_waiting_cleanup_evt_ = false;
  std::vector<uint8_t> deferred_watch_connect_cmd_;
  std::unordered_set<uint16_t> watch_conn_handles_;
  std::unordered_set<uint16_t> watch_cleanup_disconnect_handles_;
  std::unordered_map<uint16_t, uint16_t> watch_acl_inflight_;
  uint16_t watch_acl_inflight_total_ = 0;

  // Watch H4 AF_LOCAL SOCK_STREAM transport state.
  // Only io_thread_ performs recv/send/close on active_watch_fd_.
  int wake_pipe_[2] = {-1, -1};
  int pending_new_watch_fd_ = -1;
  bool has_pending_new_watch_fd_ = false;
  bool close_watch_requested_ = false;
  bool watch_client_attached_ = false;
  bool io_thread_started_ = false;
  bool io_thread_failed_ = false;
  bool stop_requested_ = false;
  std::thread io_thread_;
  std::vector<uint8_t> watch_rx_buf_;
  struct WatchTxFrame {
    std::vector<uint8_t> bytes;
    size_t offset = 0;
    bool is_adv_report = false;
    bool in_flight = false;
  };
  std::deque<WatchTxFrame> watch_tx_queue_;
};

}  // namespace bluetooth::hal

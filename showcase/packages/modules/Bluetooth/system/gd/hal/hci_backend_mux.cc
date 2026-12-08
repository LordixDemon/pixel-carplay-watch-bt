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

#include "hal/hci_backend_mux.h"

#include <bluetooth/log.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace bluetooth::hal {

namespace {

constexpr uint8_t kH4Command = 0x01;
constexpr uint8_t kH4Acl = 0x02;
constexpr uint8_t kH4Event = 0x04;

// Standard Bluetooth HCI Command Opcodes
constexpr uint16_t kOpDisconnect = 0x0406;
constexpr uint16_t kOpReadRemoteVersionInfo = 0x041D;
constexpr uint16_t kOpSetEventMask = 0x0C01;
constexpr uint16_t kOpReset = 0x0C03;
constexpr uint16_t kOpReadBufferSize = 0x1005;
constexpr uint16_t kOpReadBdAddr = 0x1009;
constexpr uint16_t kOpReadRssi = 0x1405;
constexpr uint16_t kOpLeSetEventMask = 0x2001;
constexpr uint16_t kOpLeReadBufferSizeV1 = 0x2002;
constexpr uint16_t kOpLeReadLocalSupportedFeatures = 0x2003;
constexpr uint16_t kOpLeSetRandomAddress = 0x2005;
constexpr uint16_t kOpLeSetAdvParams = 0x2006;
constexpr uint16_t kOpLeSetAdvData = 0x2008;
constexpr uint16_t kOpLeSetScanRspData = 0x2009;
constexpr uint16_t kOpLeSetAdvEnable = 0x200A;
constexpr uint16_t kOpLeSetScanParams = 0x200B;
constexpr uint16_t kOpLeSetScanEnable = 0x200C;
constexpr uint16_t kOpLeCreateConnection = 0x200D;
constexpr uint16_t kOpLeCreateConnectionCancel = 0x200E;
constexpr uint16_t kOpLeConnectionUpdate = 0x2013;
constexpr uint16_t kOpLeReadRemoteFeatures = 0x2016;
constexpr uint16_t kOpLeStartEncryption = 0x2019;
constexpr uint16_t kOpLeRemoteConnParamReqReply = 0x2020;
constexpr uint16_t kOpLeRemoteConnParamReqNegReply = 0x2021;
constexpr uint16_t kOpLeSetDataLength = 0x2022;
constexpr uint16_t kOpLeWriteSuggestedDefaultDataLength = 0x2024;
constexpr uint16_t kOpLeReadMaxDataLength = 0x202F;
constexpr uint16_t kOpLeSetDefaultPhy = 0x2031;
constexpr uint16_t kOpLeSetPhy = 0x2032;
constexpr uint16_t kOpLeSetExtScanParams = 0x2041;
constexpr uint16_t kOpLeSetExtScanEnable = 0x2042;
constexpr uint16_t kOpLeExtCreateConnection = 0x2043;
constexpr uint16_t kOpLeReadBufferSizeV2 = 0x2060;

// Standard Bluetooth HCI Event Codes
constexpr uint8_t kEvtConnectionComplete = 0x03;
constexpr uint8_t kEvtDisconnectionComplete = 0x05;
constexpr uint8_t kEvtEncryptionChangeV1 = 0x08;
constexpr uint8_t kEvtReadRemoteVersionComplete = 0x0C;
constexpr uint8_t kEvtCommandComplete = 0x0E;
constexpr uint8_t kEvtCommandStatus = 0x0F;
constexpr uint8_t kEvtHardwareError = 0x10;
constexpr uint8_t kEvtNumberOfCompletedPackets = 0x13;
constexpr uint8_t kEvtSyncConnectionComplete = 0x2C;
constexpr uint8_t kEvtEncryptionKeyRefreshComplete = 0x30;
constexpr uint8_t kEvtLeMeta = 0x3E;
constexpr uint8_t kEvtEncryptionChangeV2 = 0x59;

// LE Meta Subevent Codes
constexpr uint8_t kLeSubConnComplete = 0x01;
constexpr uint8_t kLeSubAdvReport = 0x02;
constexpr uint8_t kLeSubConnUpdateComplete = 0x03;
constexpr uint8_t kLeSubReadRemoteFeaturesComplete = 0x04;
constexpr uint8_t kLeSubLtkRequest = 0x05;
constexpr uint8_t kLeSubRemoteConnParamReq = 0x06;
constexpr uint8_t kLeSubDataLengthChange = 0x07;
constexpr uint8_t kLeSubEnhancedConnComplete = 0x0A;
constexpr uint8_t kLeSubPhyUpdateComplete = 0x0C;
constexpr uint8_t kLeSubExtAdvReport = 0x0D;
constexpr uint8_t kLeSubScanTimeout = 0x11;
constexpr uint8_t kLeSubChannelSelectionAlg = 0x14;
constexpr uint8_t kLeSubEnhancedConnCompleteV2 = 0x29;

// HCI Error Codes
constexpr uint8_t kErrSuccess = 0x00;
constexpr uint8_t kErrUnknownCommand = 0x01;
constexpr uint8_t kErrUnknownConnection = 0x02;
constexpr uint8_t kErrCommandDisallowed = 0x0C;
constexpr uint8_t kErrInvalidParams = 0x12;

constexpr size_t kMaxWatchTxQueueSize = 512;
constexpr size_t kMaxWatchQueuedCmds = 8;
constexpr size_t kMaxWatchAclPayload = 4096;
constexpr int kWatchSocketBufBytes = 256 * 1024;
constexpr uint8_t kMaxNumCompletedPacketsHandles = 63;

std::mutex g_active_mux_mu;
std::weak_ptr<HciBackendMux> g_active_mux;
HciBackendMux* g_active_mux_raw = nullptr;

bool SetNonBlocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool IsHandleGatedWatchOpcode(uint16_t opcode, bool* is_async) {
  switch (opcode) {
    case kOpDisconnect:
    case kOpReadRemoteVersionInfo:
    case kOpLeConnectionUpdate:
    case kOpLeReadRemoteFeatures:
    case kOpLeStartEncryption:
    case kOpLeSetPhy:
      *is_async = true;
      return true;
    case kOpReadRssi:
    case kOpLeRemoteConnParamReqReply:
    case kOpLeRemoteConnParamReqNegReply:
    case kOpLeSetDataLength:
      *is_async = false;
      return true;
    default:
      return false;
  }
}

bool IsLegacyLeOpcode(uint16_t opcode, bool* is_async) {
  switch (opcode) {
    case kOpLeSetAdvParams:
    case kOpLeSetAdvData:
    case kOpLeSetScanRspData:
    case kOpLeSetAdvEnable:
    case kOpLeSetScanParams:
    case kOpLeSetScanEnable:
      *is_async = false;
      return true;
    case kOpLeCreateConnection:
      *is_async = true;
      return true;
    default:
      return false;
  }
}

size_t Popcount8(uint8_t value) {
  size_t count = 0;
  while (value != 0) {
    count += (value & 1u);
    value >>= 1;
  }
  return count;
}

}  // namespace

class HciBackendMux::CallbackBridge : public HciBackendCallbacks {
public:
  explicit CallbackBridge(std::weak_ptr<HciBackendMux> owner)
      : owner_(std::move(owner)) {}

  void initializationComplete() override {
    if (auto mux = owner_.lock()) {
      mux->OnRealInitComplete();
    }
  }

  void hciEventReceived(const std::vector<uint8_t>& packet) override {
    if (auto mux = owner_.lock()) {
      mux->OnRealHciEvent(packet);
    }
  }

  void aclDataReceived(const std::vector<uint8_t>& packet) override {
    if (auto mux = owner_.lock()) {
      mux->OnRealAclData(packet);
    }
  }

  void scoDataReceived(const std::vector<uint8_t>& packet) override {
    if (auto mux = owner_.lock()) {
      mux->OnRealScoData(packet);
    }
  }

  void isoDataReceived(const std::vector<uint8_t>& packet) override {
    if (auto mux = owner_.lock()) {
      mux->OnRealIsoData(packet);
    }
  }

private:
  std::weak_ptr<HciBackendMux> owner_;
};

std::shared_ptr<HciBackendMux> HciBackendMux::Wrap(
        std::shared_ptr<HciBackend> real_backend, bool register_as_active) {
  auto mux = std::make_shared<HciBackendMux>(std::move(real_backend));
  mux->register_as_active_on_init_ = register_as_active;
  return mux;
}

bool HciBackendMux::OpenActiveClientFd(int* out_fd) {
  if (out_fd == nullptr) {
    return false;
  }
  *out_fd = -1;
  std::shared_ptr<HciBackendMux> mux;
  {
    std::lock_guard<std::mutex> lock(g_active_mux_mu);
    mux = g_active_mux.lock();
  }
  if (!mux) {
    log::warn("hci_mux: OpenActiveClientFd rejected (no active HCI backend)");
    return false;
  }
  return mux->OpenClientFd(out_fd);
}

void HciBackendMux::CloseActiveClient() {
  std::shared_ptr<HciBackendMux> mux;
  {
    std::lock_guard<std::mutex> lock(g_active_mux_mu);
    mux = g_active_mux.lock();
  }
  if (mux) {
    mux->CloseClient();
  }
}

HciBackendMux::HciBackendMux(std::shared_ptr<HciBackend> real_backend)
    : real_backend_(std::move(real_backend)) {
  if (pipe2(wake_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
    log::error("hci_mux: failed to create wakeup pipe: {}", strerror(errno));
    wake_pipe_[0] = -1;
    wake_pipe_[1] = -1;
  }
}

HciBackendMux::~HciBackendMux() {
  Shutdown();
  if (wake_pipe_[0] >= 0) {
    close(wake_pipe_[0]);
    wake_pipe_[0] = -1;
  }
  if (wake_pipe_[1] >= 0) {
    close(wake_pipe_[1]);
    wake_pipe_[1] = -1;
  }
}

void HciBackendMux::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (registered_as_active_) {
      std::lock_guard<std::mutex> active_lock(g_active_mux_mu);
      auto active = g_active_mux.lock();
      if (active.get() == this || g_active_mux_raw == this) {
        g_active_mux.reset();
        g_active_mux_raw = nullptr;
      }
      registered_as_active_ = false;
    }
    stop_requested_ = true;
    initialized_ = false;
    stock_callbacks_.reset();
    watch_client_attached_ = false;
    close_watch_requested_ = false;
    real_tx_queue_.clear();
    watch_tx_queue_.clear();
    if (pending_new_watch_fd_ >= 0) {
      close(pending_new_watch_fd_);
      pending_new_watch_fd_ = -1;
      has_pending_new_watch_fd_ = false;
    }
  }
  WakeIoThread();
  if (io_thread_.joinable() && io_thread_.get_id() != std::this_thread::get_id()) {
    io_thread_.join();
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    io_thread_started_ = false;
  }
  {
    std::lock_guard<std::mutex> tx_lock(hal_tx_mu_);
    real_backend_.reset();
  }
}

void HciBackendMux::initialize(std::shared_ptr<HciBackendCallbacks> callbacks) {
  std::shared_ptr<HciBackend> backend;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_) {
      return;
    }
    stock_callbacks_ = std::move(callbacks);
  }
  {
    std::lock_guard<std::mutex> tx_lock(hal_tx_mu_);
    backend = real_backend_;
  }
  if (!backend) {
    return;
  }
  callback_bridge_ = std::make_shared<CallbackBridge>(weak_from_this());
  backend->initialize(callback_bridge_);
}

bool HciBackendMux::OpenClientFd(int* out_fd) {
  if (out_fd == nullptr) {
    return false;
  }
  *out_fd = -1;
  if (wake_pipe_[0] < 0 || wake_pipe_[1] < 0) {
    return false;
  }

  int fds[2] = {-1, -1};
  if (socketpair(AF_LOCAL, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
    log::error("hci_mux: socketpair failed: {}", strerror(errno));
    return false;
  }
  if (!SetNonBlocking(fds[0])) {
    close(fds[0]);
    close(fds[1]);
    return false;
  }
  int buf_sz = kWatchSocketBufBytes;
  (void)setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
  (void)setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
  (void)setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
  (void)setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));

  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_ || !initialized_ || io_thread_failed_) {
      close(fds[0]);
      close(fds[1]);
      return false;
    }
    if (pending_new_watch_fd_ >= 0) {
      close(pending_new_watch_fd_);
    }
    pending_new_watch_fd_ = fds[0];
    has_pending_new_watch_fd_ = true;
    close_watch_requested_ = false;
    watch_client_attached_ = true;
    StartIoThreadLocked();
  }
  WakeIoThread();
  *out_fd = fds[1];
  log::info("hci_mux: opened shared H4 client channel");
  return true;
}

void HciBackendMux::CloseClient() {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_) {
      return;
    }
    if (pending_new_watch_fd_ >= 0) {
      close(pending_new_watch_fd_);
      pending_new_watch_fd_ = -1;
      has_pending_new_watch_fd_ = false;
    }
    bool had_state = watch_client_attached_ || !watch_conn_handles_.empty() ||
                     watch_scan_enabled_ || watch_connect_pending_;
    watch_client_attached_ = false;
    close_watch_requested_ = true;
    watch_tx_queue_.clear();
    if (had_state) {
      CleanupWatchStateLocked(/*notify_watch=*/false, &work, /*queue_async_hal_tx=*/true);
    }
    work.wake_io_thread = true;
  }
  log::info("hci_mux: CloseClient requested; revoked Watch H4 session");
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/false);
}

void HciBackendMux::StartIoThreadLocked() {
  if (io_thread_started_ || stop_requested_ || io_thread_failed_) {
    return;
  }
  if (wake_pipe_[0] < 0 || wake_pipe_[1] < 0) {
    return;
  }
  if (io_thread_.joinable()) {
    return;
  }
  io_thread_started_ = true;
  io_thread_ = std::thread([this]() { IoThreadLoop(); });
}

void HciBackendMux::WakeIoThread() {
  if (wake_pipe_[1] >= 0) {
    uint8_t byte = 1;
    ssize_t ignored = write(wake_pipe_[1], &byte, 1);
    (void)ignored;
  }
}

void HciBackendMux::DrainRealTxQueue() {
  while (true) {
    RealTxItem item;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stop_requested_ || real_tx_queue_.empty()) {
        break;
      }
      item = std::move(real_tx_queue_.front());
      real_tx_queue_.pop_front();
    }
    std::lock_guard<std::mutex> tx_lock(hal_tx_mu_);
    if (!real_backend_) {
      break;
    }
    if (item.type == RealTxItem::Type::kCmd) {
      real_backend_->sendHciCommand(item.packet);
    } else {
      real_backend_->sendAclData(item.packet);
    }
  }
}

void HciBackendMux::IoThreadLoop() {
  int active_fd = -1;
  uint8_t read_buf[4096];

  while (true) {
    OutboundWork swap_work;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stop_requested_) {
        break;
      }
      if (close_watch_requested_) {
        close_watch_requested_ = false;
        if (active_fd >= 0) {
          close(active_fd);
          active_fd = -1;
        }
        watch_rx_buf_.clear();
        watch_tx_queue_.clear();
      }
      if (has_pending_new_watch_fd_) {
        if (active_fd >= 0) {
          close(active_fd);
          active_fd = -1;
          watch_rx_buf_.clear();
          watch_tx_queue_.clear();
          CleanupWatchStateLocked(/*notify_watch=*/false, &swap_work,
                                  /*queue_async_hal_tx=*/true);
        }
        active_fd = pending_new_watch_fd_;
        pending_new_watch_fd_ = -1;
        has_pending_new_watch_fd_ = false;
        watch_client_attached_ = (active_fd >= 0);
      }
    }
    ExecuteOutbound(std::move(swap_work), /*allow_direct_hal_tx=*/false);
    DrainRealTxQueue();

    bool has_tx = false;
    bool has_more_work = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stop_requested_) {
        break;
      }
      if (!real_tx_queue_.empty() || has_pending_new_watch_fd_ || close_watch_requested_) {
        has_more_work = true;
      }
      has_tx = (active_fd >= 0 && !watch_tx_queue_.empty());
    }
    if (has_more_work) {
      continue;
    }

    struct pollfd pfds[2];
    nfds_t nfds = 1;
    pfds[0].fd = wake_pipe_[0];
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;

    if (active_fd >= 0) {
      pfds[1].fd = active_fd;
      pfds[1].events = static_cast<short>(POLLIN | (has_tx ? POLLOUT : 0));
      pfds[1].revents = 0;
      nfds = 2;
    }

    int rc = poll(pfds, nfds, -1);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      log::error("hci_mux: poll error: {}", strerror(errno));
      break;
    }

    if (pfds[0].revents & POLLIN) {
      uint8_t drain[64];
      while (read(wake_pipe_[0], drain, sizeof(drain)) > 0) {
      }
    }

    // Drain any queued HAL TX items promptly upon wakeup before handling socket I/O.
    DrainRealTxQueue();

    if (nfds == 2 && active_fd >= 0) {
      bool disconnect = false;
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (stop_requested_ || close_watch_requested_) {
          close_watch_requested_ = false;
          close(active_fd);
          active_fd = -1;
          watch_rx_buf_.clear();
          watch_tx_queue_.clear();
          continue;
        }
      }

      if (pfds[1].revents & (POLLERR | POLLNVAL)) {
        disconnect = true;
      }

      if (!disconnect && (pfds[1].revents & POLLIN)) {
        while (true) {
          ssize_t n = recv(active_fd, read_buf, sizeof(read_buf), MSG_DONTWAIT);
          if (n > 0) {
            if (!ProcessWatchRxBytes(read_buf, static_cast<size_t>(n))) {
              disconnect = true;
              break;
            }
          } else if (n == 0) {
            disconnect = true;
            break;
          } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
              break;
            }
            if (errno == EINTR) {
              continue;
            }
            disconnect = true;
            break;
          }
        }
      }

      if (!disconnect && (pfds[1].revents & POLLOUT)) {
        while (true) {
          std::vector<uint8_t> chunk;
          size_t offset = 0;
          {
            std::lock_guard<std::mutex> lock(mu_);
            if (watch_tx_queue_.empty() || has_pending_new_watch_fd_ || close_watch_requested_ ||
                stop_requested_) {
              break;
            }
            watch_tx_queue_.front().in_flight = true;
            chunk = watch_tx_queue_.front().bytes;
            offset = watch_tx_queue_.front().offset;
          }
          if (offset >= chunk.size()) {
            std::lock_guard<std::mutex> lock(mu_);
            if (!watch_tx_queue_.empty() && watch_tx_queue_.front().in_flight) {
              watch_tx_queue_.pop_front();
            }
            continue;
          }
          ssize_t n = send(active_fd, chunk.data() + offset, chunk.size() - offset,
                           MSG_NOSIGNAL | MSG_DONTWAIT);
          if (n > 0) {
            std::lock_guard<std::mutex> lock(mu_);
            if (!watch_tx_queue_.empty() && watch_tx_queue_.front().in_flight) {
              watch_tx_queue_.front().offset += static_cast<size_t>(n);
              watch_tx_queue_.front().in_flight = false;
              if (watch_tx_queue_.front().offset >= watch_tx_queue_.front().bytes.size()) {
                watch_tx_queue_.pop_front();
              }
            }
          } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::lock_guard<std::mutex> lock(mu_);
            if (!watch_tx_queue_.empty() && watch_tx_queue_.front().in_flight) {
              watch_tx_queue_.front().in_flight = false;
            }
            break;
          } else if (n < 0 && errno == EINTR) {
            continue;
          } else {
            {
              std::lock_guard<std::mutex> lock(mu_);
              if (!watch_tx_queue_.empty() && watch_tx_queue_.front().in_flight) {
                watch_tx_queue_.front().in_flight = false;
              }
            }
            disconnect = true;
            break;
          }
        }
      }

      if (!disconnect && (pfds[1].revents & POLLHUP)) {
        disconnect = true;
      }

      if (disconnect) {
        close(active_fd);
        active_fd = -1;
        OnWatchDisconnected();
      }
    }
  }

  if (active_fd >= 0) {
    close(active_fd);
    active_fd = -1;
  }

  bool unexpected_exit = false;
  OutboundWork exit_work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    unexpected_exit = !stop_requested_;
    if (unexpected_exit) {
      io_thread_started_ = false;
      io_thread_failed_ = true;
      watch_rx_buf_.clear();
      watch_tx_queue_.clear();
      watch_client_attached_ = false;
      close_watch_requested_ = false;
      if (pending_new_watch_fd_ >= 0) {
        close(pending_new_watch_fd_);
        pending_new_watch_fd_ = -1;
        has_pending_new_watch_fd_ = false;
      }
      CleanupWatchStateLocked(/*notify_watch=*/false, &exit_work, /*queue_async_hal_tx=*/true);
    }
  }
  if (unexpected_exit) {
    DrainRealTxQueue();
  }
}

bool HciBackendMux::ProcessWatchRxBytes(const uint8_t* data, size_t len) {
  watch_rx_buf_.insert(watch_rx_buf_.end(), data, data + len);

  size_t consumed = 0;
  while (consumed < watch_rx_buf_.size()) {
    const uint8_t* p = watch_rx_buf_.data() + consumed;
    size_t avail = watch_rx_buf_.size() - consumed;
    uint8_t h4_type = p[0];

    if (h4_type == kH4Command) {
      if (avail < 4) {
        break;
      }
      size_t param_len = p[3];
      size_t frame_len = 4 + param_len;
      if (avail < frame_len) {
        break;
      }
      std::vector<uint8_t> cmd(p + 1, p + frame_len);
      consumed += frame_len;
      HandleWatchCommand(cmd);
    } else if (h4_type == kH4Acl) {
      if (avail < 5) {
        break;
      }
      size_t data_len = static_cast<size_t>(p[3]) | (static_cast<size_t>(p[4]) << 8);
      if (data_len > kMaxWatchAclPayload) {
        log::warn("hci_mux: dropping Watch client with oversized ACL len={}", data_len);
        return false;
      }
      size_t frame_len = 5 + data_len;
      if (avail < frame_len) {
        break;
      }
      std::vector<uint8_t> acl(p + 1, p + frame_len);
      consumed += frame_len;
      if (!HandleWatchAcl(acl)) {
        return false;
      }
    } else {
      log::warn("hci_mux: invalid Watch H4 packet type=0x{:02x}", h4_type);
      return false;
    }
  }

  if (consumed > 0) {
    watch_rx_buf_.erase(watch_rx_buf_.begin(), watch_rx_buf_.begin() + consumed);
  }
  return true;
}

void HciBackendMux::OnWatchDisconnected() {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    watch_rx_buf_.clear();
    watch_tx_queue_.clear();
    if (!has_pending_new_watch_fd_) {
      watch_client_attached_ = false;
    }
    CleanupWatchStateLocked(/*notify_watch=*/false, &work, /*queue_async_hal_tx=*/true);
  }
  log::info("hci_mux: shared H4 client disconnected; cleaned up Watch state");
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/false);
}

void HciBackendMux::ExecuteOutbound(OutboundWork&& work, bool allow_direct_hal_tx) {
  std::shared_ptr<HciBackendCallbacks> cb;
  if (!work.stock_events.empty() || !work.stock_acls.empty() || !work.stock_scos.empty() ||
      !work.stock_isos.empty()) {
    std::lock_guard<std::mutex> lock(mu_);
    cb = stock_callbacks_;
  }

  if (allow_direct_hal_tx && !work.direct_real_cmds.empty()) {
    std::lock_guard<std::mutex> tx_lock(hal_tx_mu_);
    if (real_backend_) {
      for (const auto& cmd : work.direct_real_cmds) {
        real_backend_->sendHciCommand(cmd);
      }
    }
  }

  if (cb) {
    for (const auto& evt : work.stock_events) {
      cb->hciEventReceived(evt);
    }
    for (const auto& acl : work.stock_acls) {
      cb->aclDataReceived(acl);
    }
    for (const auto& sco : work.stock_scos) {
      cb->scoDataReceived(sco);
    }
    for (const auto& iso : work.stock_isos) {
      cb->isoDataReceived(iso);
    }
  }
  if (work.wake_io_thread) {
    WakeIoThread();
  }
}

void HciBackendMux::QueueRealTxLocked(RealTxItem::Type type, std::vector<uint8_t> packet,
                                               OutboundWork* work) {
  if (stop_requested_) {
    return;
  }
  real_tx_queue_.push_back({type, std::move(packet)});
  StartIoThreadLocked();
  work->wake_io_thread = true;
}

void HciBackendMux::QueueWatchPacketLocked(uint8_t h4_type,
                                                    const std::vector<uint8_t>& payload,
                                                    bool is_adv_report, OutboundWork* work) {
  if (!watch_client_attached_) {
    return;
  }
  if (watch_tx_queue_.size() >= kMaxWatchTxQueueSize) {
    if (is_adv_report) {
      return;
    }
    auto it = std::find_if(watch_tx_queue_.begin(), watch_tx_queue_.end(),
                           [](const WatchTxFrame& f) {
                             return f.is_adv_report && !f.in_flight && f.offset == 0;
                           });
    if (it != watch_tx_queue_.end()) {
      watch_tx_queue_.erase(it);
    } else {
      log::warn(
              "hci_mux: Watch TX queue saturated with non-evictable packets "
              "(type=0x{:02x}); disconnecting Watch client",
              h4_type);
      watch_client_attached_ = false;
      close_watch_requested_ = true;
      watch_tx_queue_.clear();
      CleanupWatchStateLocked(/*notify_watch=*/false, work, /*queue_async_hal_tx=*/true);
      work->wake_io_thread = true;
      return;
    }
  }
  WatchTxFrame frame;
  frame.bytes.reserve(1 + payload.size());
  frame.bytes.push_back(h4_type);
  frame.bytes.insert(frame.bytes.end(), payload.begin(), payload.end());
  frame.is_adv_report = is_adv_report;
  watch_tx_queue_.push_back(std::move(frame));
  work->wake_io_thread = true;
}

size_t HciBackendMux::CountWatchQueuedCmdsLocked() const {
  size_t count = 0;
  for (const auto& cmd : cmd_queue_) {
    if (cmd.owner == CmdOwner::kWatch) {
      ++count;
    }
  }
  return count;
}

void HciBackendMux::ReleaseWatchAclInflightForHandleLocked(uint16_t handle) {
  auto it = watch_acl_inflight_.find(handle);
  if (it != watch_acl_inflight_.end()) {
    watch_acl_inflight_total_ =
            (watch_acl_inflight_total_ >= it->second) ? (watch_acl_inflight_total_ - it->second) : 0;
    watch_acl_inflight_.erase(it);
  }
}

HciBackendMux::PendingCmd HciBackendMux::MakePendingCmd(
        CmdOwner owner, uint16_t opcode, std::vector<uint8_t> packet, InternalTag tag,
        uint16_t target_handle) {
  PendingCmd cmd;
  cmd.owner = owner;
  cmd.opcode = opcode;
  cmd.intended_scan_enable =
          (opcode == kOpLeSetExtScanEnable && packet.size() >= 4 && packet[3] != 0);
  cmd.packet = std::move(packet);
  cmd.tag = tag;
  cmd.target_handle = target_handle;
  cmd.is_watch_origin = (owner == CmdOwner::kWatch);
  return cmd;
}

bool HciBackendMux::ValidateWatchExtCreateConnection(const std::vector<uint8_t>& cmd) {
  if (cmd.size() < 13) {
    return false;
  }
  // Initiator_Filter_Policy (cmd[3]) must be 0x00 (direct peer address only; never Filter Accept
  // List 0x01).
  if (cmd[3] != 0x00) {
    return false;
  }
  // Own_Address_Type (cmd[4]) must be 0x00 or 0x01 (never Resolving List 0x02/0x03).
  if (cmd[4] > 0x01) {
    return false;
  }
  uint8_t initiating_phys = cmd[12];
  if (initiating_phys == 0 || (initiating_phys & ~0x07u) != 0) {
    return false;
  }
  size_t expected_len = 13u + Popcount8(initiating_phys & 0x07u) * 16u;
  return cmd.size() == expected_len;
}

bool HciBackendMux::ValidateWatchExtScanParams(const std::vector<uint8_t>& cmd) {
  if (cmd.size() < 6) {
    return false;
  }
  // Own_Address_Type (cmd[3]) must be 0x00 or 0x01 (no Resolving List).
  if (cmd[3] > 0x01) {
    return false;
  }
  // Scanning_Filter_Policy (cmd[4]) must be 0x00 (basic unfiltered).
  if (cmd[4] != 0x00) {
    return false;
  }
  // Scanning_PHYs (cmd[5]): bit 0 = LE 1M, bit 2 = LE Coded.
  uint8_t scanning_phys = cmd[5];
  if (scanning_phys == 0 || (scanning_phys & ~0x05u) != 0) {
    return false;
  }
  size_t expected_len = 6u + Popcount8(scanning_phys & 0x05u) * 5u;
  return cmd.size() == expected_len;
}

void HciBackendMux::EnqueueCmdLocked(PendingCmd cmd, OutboundWork* work,
                                              bool queue_async_hal_tx) {
  if (cmd.packet.size() < 3 || cmd.opcode == 0x0000) {
    log::warn("hci_mux: refused to enqueue malformed HCI command len={} op=0x{:04x}",
              cmd.packet.size(), cmd.opcode);
    return;
  }
  cmd_queue_.push_back(std::move(cmd));
  PumpNextCmdLocked(work, queue_async_hal_tx);
}

void HciBackendMux::EnqueueCmdBundleLocked(std::vector<PendingCmd> bundle,
                                                    OutboundWork* work, bool queue_async_hal_tx,
                                                    bool is_watch_origin) {
  if (bundle.empty()) {
    return;
  }
  uint64_t bid = (bundle.size() > 1) ? next_bundle_id_++ : 0;
  for (auto& cmd : bundle) {
    if (cmd.packet.size() < 3 || cmd.opcode == 0x0000) {
      log::warn("hci_mux: skipped malformed bundled HCI command len={} op=0x{:04x}",
                cmd.packet.size(), cmd.opcode);
      continue;
    }
    cmd.bundle_id = bid;
    cmd.is_watch_origin = is_watch_origin;
    cmd_queue_.push_back(std::move(cmd));
  }
  PumpNextCmdLocked(work, queue_async_hal_tx);
}

void HciBackendMux::PumpNextCmdLocked(OutboundWork* work, bool queue_async_hal_tx) {
  while (inflight_owner_ == CmdOwner::kNone && !cmd_queue_.empty()) {
    auto chosen = cmd_queue_.begin();

    if (active_bundle_id_ != 0) {
      auto bundle_it = std::find_if(cmd_queue_.begin(), cmd_queue_.end(),
                                    [this](const PendingCmd& c) {
                                      return c.bundle_id == active_bundle_id_;
                                    });
      if (bundle_it != cmd_queue_.end()) {
        chosen = bundle_it;
      } else {
        active_bundle_id_ = 0;
      }
    }

    if (active_bundle_id_ == 0) {
      // Prioritize Stock / non-Watch-origin Internal commands ahead of standalone or unstarted
      // Watch-origin commands so Stock BT can never starve behind Watch traffic.
      if (chosen->owner == CmdOwner::kWatch || chosen->is_watch_origin) {
        auto prio_it = std::find_if(cmd_queue_.begin(), cmd_queue_.end(),
                                    [](const PendingCmd& c) {
                                      return c.owner != CmdOwner::kWatch && !c.is_watch_origin;
                                    });
        if (prio_it != cmd_queue_.end()) {
          chosen = prio_it;
        }
      }
      if (chosen->bundle_id != 0) {
        active_bundle_id_ = chosen->bundle_id;
      }
    }

    PendingCmd next = std::move(*chosen);
    cmd_queue_.erase(chosen);

    if (next.owner == CmdOwner::kInternal && next.tag == InternalTag::kResumeScanAfterCmd) {
      if (!(stock_scan_enabled_ || watch_scan_enabled_) || scan_paused_for_watch_connect_) {
        real_scan_enabled_ = false;
        continue;
      }
      real_scan_enabled_ = true;
    }

    inflight_owner_ = next.owner;
    inflight_opcode_ = next.opcode;
    inflight_tag_ = next.tag;
    inflight_target_handle_ = next.target_handle;
    inflight_intended_scan_enable_ = next.intended_scan_enable;
    if (queue_async_hal_tx) {
      QueueRealTxLocked(RealTxItem::Type::kCmd, std::move(next.packet), work);
    } else {
      work->direct_real_cmds.push_back(std::move(next.packet));
    }
  }
}

void HciBackendMux::sendHciCommand(const std::vector<uint8_t>& command) {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_) {
      return;
    }
    if (command.size() < 3) {
      log::warn("hci_mux: dropping malformed Stock HCI command len={}", command.size());
      return;
    }
    uint16_t opcode = ReadLe16(command, 0);
    if (opcode == 0x0000) {
      log::warn("hci_mux: dropping Stock HCI command with opcode 0x0000");
      return;
    }

    if (opcode == kOpReset) {
      stock_has_random_addr_ = false;
      stock_random_addr_dirty_ = false;
      watch_has_random_addr_ = false;
      controller_has_watch_addr_ = false;
      stock_scan_enabled_ = false;
      watch_scan_enabled_ = false;
      real_scan_enabled_ = false;
      scan_paused_for_watch_connect_ = false;
      watch_modified_scan_params_ = false;
      stock_scan_params_dirty_ = false;
      stock_connect_pending_ = false;
      stock_connect_suspended_ = false;
      awaiting_internal_stock_cancel_evt_ = false;
      stock_cancelled_during_defer_ = false;
      watch_connect_pending_ = false;
      watch_connect_waiting_cleanup_evt_ = false;
      deferred_watch_connect_cmd_.clear();
      watch_conn_handles_.clear();
      watch_cleanup_disconnect_handles_.clear();
      watch_acl_inflight_.clear();
      watch_acl_inflight_total_ = 0;
      real_acl_pkt_len_ = 0;
      real_acl_num_pkts_ = 0;
      real_sco_pkt_len_ = 0;
      real_sco_num_pkts_ = 0;
      real_le_pkt_len_ = 0;
      real_le_num_pkts_ = 0;
      watch_le_num_pkts_ = 0;
      le_using_shared_acl_buffer_ = false;

      // Flush queued Watch and Internal commands so stale commands never run after HCI_Reset.
      cmd_queue_.erase(
              std::remove_if(cmd_queue_.begin(), cmd_queue_.end(),
                             [](const PendingCmd& c) { return c.owner != CmdOwner::kStock; }),
              cmd_queue_.end());
      if (inflight_owner_ != CmdOwner::kStock) {
        active_bundle_id_ = 0;
      }

      EnqueueCmdLocked(MakePendingCmd(CmdOwner::kStock, opcode, command), &work,
                       /*queue_async_hal_tx=*/false);
    } else if (opcode == kOpLeSetRandomAddress && command.size() >= 9) {
      std::memcpy(stock_random_addr_.data(), command.data() + 3, 6);
      stock_has_random_addr_ = true;
      if (watch_connect_pending_ || awaiting_internal_stock_cancel_evt_) {
        stock_random_addr_dirty_ = true;
        work.stock_events.push_back(BuildCommandComplete(opcode, kErrSuccess));
      } else if (real_scan_enabled_) {
        stock_random_addr_dirty_ = false;
        controller_has_watch_addr_ = false;
        EnqueueCmdBundleLocked(
                {
                        MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                       BuildLeSetExtScanEnable(false),
                                       InternalTag::kPauseScanForCmd),
                        MakePendingCmd(CmdOwner::kStock, opcode, command),
                        MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                       BuildLeSetExtScanEnable(true),
                                       InternalTag::kResumeScanAfterCmd),
                },
                &work, /*queue_async_hal_tx=*/false, /*is_watch_origin=*/false);
      } else {
        stock_random_addr_dirty_ = false;
        controller_has_watch_addr_ = false;
        EnqueueCmdLocked(MakePendingCmd(CmdOwner::kStock, opcode, command), &work,
                         /*queue_async_hal_tx=*/false);
      }
    } else if (opcode == kOpLeSetExtScanParams) {
      controller_uses_extended_le_ = true;
      stock_last_scan_params_ = command;
      watch_modified_scan_params_ = false;
      if (watch_connect_pending_ || awaiting_internal_stock_cancel_evt_) {
        stock_scan_params_dirty_ = true;
        work.stock_events.push_back(BuildCommandComplete(opcode, kErrSuccess));
      } else if (real_scan_enabled_) {
        stock_scan_params_dirty_ = false;
        EnqueueCmdBundleLocked(
                {
                        MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                       BuildLeSetExtScanEnable(false),
                                       InternalTag::kPauseScanForCmd),
                        MakePendingCmd(CmdOwner::kStock, opcode, command),
                        MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                       BuildLeSetExtScanEnable(true),
                                       InternalTag::kResumeScanAfterCmd),
                },
                &work, /*queue_async_hal_tx=*/false, /*is_watch_origin=*/false);
      } else {
        stock_scan_params_dirty_ = false;
        EnqueueCmdLocked(MakePendingCmd(CmdOwner::kStock, opcode, command), &work,
                         /*queue_async_hal_tx=*/false);
      }
    } else if (opcode == kOpLeSetExtScanEnable && command.size() >= 4) {
      controller_uses_extended_le_ = true;
      bool enable = (command[3] != 0);
      stock_scan_enabled_ = enable;
      if (enable) {
        stock_last_scan_enable_ = command;
      }
      if (watch_connect_pending_ || scan_paused_for_watch_connect_ ||
          awaiting_internal_stock_cancel_evt_) {
        work.stock_events.push_back(BuildCommandComplete(opcode, kErrSuccess));
      } else {
        bool want_real_scan = (stock_scan_enabled_ || watch_scan_enabled_);
        if (want_real_scan == real_scan_enabled_) {
          work.stock_events.push_back(BuildCommandComplete(opcode, kErrSuccess));
        } else {
          real_scan_enabled_ = want_real_scan;
          EnqueueCmdLocked(MakePendingCmd(CmdOwner::kStock, opcode, command), &work,
                           /*queue_async_hal_tx=*/false);
        }
      }
    } else if (opcode == kOpLeExtCreateConnection || opcode == kOpLeCreateConnection) {
      if (opcode == kOpLeExtCreateConnection) {
        controller_uses_extended_le_ = true;
      }
      stock_last_create_conn_cmd_ = command;
      stock_connect_pending_ = true;
      if (watch_connect_pending_ || awaiting_internal_stock_cancel_evt_) {
        stock_connect_suspended_ = true;
        work.stock_events.push_back(BuildCommandStatus(opcode, kErrSuccess));
      } else {
        stock_connect_suspended_ = false;
        EnqueueCmdLocked(MakePendingCmd(CmdOwner::kStock, opcode, command), &work,
                         /*queue_async_hal_tx=*/false);
      }
    } else if (opcode == kOpLeCreateConnectionCancel) {
      if (stock_connect_suspended_) {
        if (awaiting_internal_stock_cancel_evt_) {
          stock_cancelled_during_defer_ = true;
        }
        stock_connect_pending_ = false;
        stock_connect_suspended_ = false;
        work.stock_events.push_back(BuildCommandComplete(opcode, kErrSuccess));
        work.stock_events.push_back(BuildSyntheticLeEnhancedConnCompleteCancel());
      } else if (watch_connect_pending_ && !stock_connect_pending_) {
        work.stock_events.push_back(BuildCommandComplete(opcode, kErrCommandDisallowed));
      } else {
        EnqueueCmdLocked(MakePendingCmd(CmdOwner::kStock, opcode, command), &work,
                         /*queue_async_hal_tx=*/false);
      }
    } else {
      if (opcode == kOpLeReadBufferSizeV2) {
        controller_uses_extended_le_ = true;
      }
      EnqueueCmdLocked(MakePendingCmd(CmdOwner::kStock, opcode, command), &work,
                       /*queue_async_hal_tx=*/false);
    }
  }
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/true);
}

void HciBackendMux::sendAclData(const std::vector<uint8_t>& packet) {
  std::lock_guard<std::mutex> tx_lock(hal_tx_mu_);
  if (real_backend_) {
    real_backend_->sendAclData(packet);
  }
}

void HciBackendMux::sendScoData(const std::vector<uint8_t>& packet) {
  std::lock_guard<std::mutex> tx_lock(hal_tx_mu_);
  if (real_backend_) {
    real_backend_->sendScoData(packet);
  }
}

void HciBackendMux::sendIsoData(const std::vector<uint8_t>& packet) {
  std::lock_guard<std::mutex> tx_lock(hal_tx_mu_);
  if (real_backend_) {
    real_backend_->sendIsoData(packet);
  }
}

void HciBackendMux::HandleWatchCommand(const std::vector<uint8_t>& cmd) {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_ || !watch_client_attached_) {
      return;
    }
    if (cmd.size() < 3) {
      return;
    }
    uint16_t opcode = ReadLe16(cmd, 0);
    if (opcode == 0x0000) {
      QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrInvalidParams),
                             /*is_adv_report=*/false, &work);
    }
    // 1. Virtualized global setup commands (never reset or perturb Stock BT).
    else if (opcode == kOpReset) {
      CleanupWatchStateLocked(/*notify_watch=*/false, &work, /*queue_async_hal_tx=*/true);
      watch_has_random_addr_ = false;
      QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess),
                             /*is_adv_report=*/false, &work);
    } else if (opcode == kOpSetEventMask || opcode == kOpLeSetEventMask ||
               opcode == kOpLeWriteSuggestedDefaultDataLength || opcode == kOpLeSetDefaultPhy) {
      QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess),
                             /*is_adv_report=*/false, &work);
    }
    // 2. Partitioned buffer sizes & cached controller info (never synthesize fake credits).
    else if (opcode == kOpLeReadBufferSizeV1) {
      uint16_t pkt_len = watch_le_num_pkts_ > 0 ? real_le_pkt_len_ : 0;
      std::vector<uint8_t> extra = {
              static_cast<uint8_t>(pkt_len & 0xFF),
              static_cast<uint8_t>((pkt_len >> 8) & 0xFF),
              watch_le_num_pkts_,
      };
      QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess, extra),
                             /*is_adv_report=*/false, &work);
    } else if (opcode == kOpLeReadBufferSizeV2) {
      uint16_t pkt_len = watch_le_num_pkts_ > 0 ? real_le_pkt_len_ : 0;
      std::vector<uint8_t> extra = {
              static_cast<uint8_t>(pkt_len & 0xFF),
              static_cast<uint8_t>((pkt_len >> 8) & 0xFF),
              watch_le_num_pkts_,
              0x00,
              0x00,
              0x00,
      };
      QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess, extra),
                             /*is_adv_report=*/false, &work);
    } else if (opcode == kOpReadBufferSize) {
      uint16_t watch_acl_pkts = watch_le_num_pkts_;
      std::vector<uint8_t> extra = {
              static_cast<uint8_t>(real_acl_pkt_len_ & 0xFF),
              static_cast<uint8_t>((real_acl_pkt_len_ >> 8) & 0xFF),
              real_sco_pkt_len_,
              static_cast<uint8_t>(watch_acl_pkts & 0xFF),
              static_cast<uint8_t>((watch_acl_pkts >> 8) & 0xFF),
              static_cast<uint8_t>(real_sco_num_pkts_ & 0xFF),
              static_cast<uint8_t>((real_sco_num_pkts_ >> 8) & 0xFF),
      };
      QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess, extra),
                             /*is_adv_report=*/false, &work);
    } else if (opcode == kOpReadBdAddr) {
      if (has_bd_addr_) {
        std::vector<uint8_t> extra(bd_addr_.begin(), bd_addr_.end());
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess, extra),
                               /*is_adv_report=*/false, &work);
      } else if (CountWatchQueuedCmdsLocked() >= kMaxWatchQueuedCmds) {
        QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      } else {
        EnqueueCmdLocked(MakePendingCmd(CmdOwner::kWatch, opcode, cmd), &work,
                         /*queue_async_hal_tx=*/true);
      }
    } else if (opcode == kOpLeReadLocalSupportedFeatures || opcode == kOpLeReadMaxDataLength) {
      if (CountWatchQueuedCmdsLocked() >= kMaxWatchQueuedCmds) {
        QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      } else {
        EnqueueCmdLocked(MakePendingCmd(CmdOwner::kWatch, opcode, cmd), &work,
                         /*queue_async_hal_tx=*/true);
      }
    }
    // 3. Shadowed random address (applied atomically during Watch connect window).
    else if (opcode == kOpLeSetRandomAddress) {
      if (cmd.size() < 9) {
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrInvalidParams),
                               /*is_adv_report=*/false, &work);
      } else {
        std::memcpy(watch_random_addr_.data(), cmd.data() + 3, 6);
        watch_has_random_addr_ = true;
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess),
                               /*is_adv_report=*/false, &work);
      }
    }
    // 4. Reject Legacy LE scan/adv/connect in BT 5 Extended LE mode (Core Spec Vol 4 Part E 3.1.1)
    //    so HalTransportSession cleanly switches to Extended LE (0x2041/0x2042/0x2043).
    else if (bool legacy_async = false;
             controller_uses_extended_le_ && IsLegacyLeOpcode(opcode, &legacy_async)) {
      if (legacy_async) {
        QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      } else {
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      }
    }
    // 5. Multiplexed Extended LE Scan Parameters (0x2041) & Enable (0x2042).
    else if (opcode == kOpLeSetExtScanParams) {
      if (!ValidateWatchExtScanParams(cmd)) {
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrInvalidParams),
                               /*is_adv_report=*/false, &work);
      } else if (watch_connect_pending_ || awaiting_internal_stock_cancel_evt_) {
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      } else if (stock_scan_enabled_) {
        // Never overwrite Stock's active scan parameters while Stock is scanning.
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess),
                               /*is_adv_report=*/false, &work);
      } else if (CountWatchQueuedCmdsLocked() >= kMaxWatchQueuedCmds) {
        QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      } else {
        std::vector<PendingCmd> bundle;
        if (real_scan_enabled_) {
          bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                          BuildLeSetExtScanEnable(false),
                                          InternalTag::kPauseScanForCmd));
        }
        if (!stock_has_random_addr_ && watch_has_random_addr_ && !controller_has_watch_addr_) {
          controller_has_watch_addr_ = true;
          bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetRandomAddress,
                                          BuildLeSetRandomAddress(watch_random_addr_),
                                          InternalTag::kSetWatchRandomAddr));
        }
        bundle.push_back(MakePendingCmd(CmdOwner::kWatch, opcode, cmd));
        if (real_scan_enabled_) {
          bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                          BuildLeSetExtScanEnable(true),
                                          InternalTag::kResumeScanAfterCmd));
        }
        watch_modified_scan_params_ = true;
        EnqueueCmdBundleLocked(std::move(bundle), &work, /*queue_async_hal_tx=*/true,
                               /*is_watch_origin=*/true);
      }
    } else if (opcode == kOpLeSetExtScanEnable) {
      if (cmd.size() != 9 || cmd[3] > 0x01) {
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrInvalidParams),
                               /*is_adv_report=*/false, &work);
      } else {
        bool enable = (cmd[3] != 0);
        bool want_real_scan = (stock_scan_enabled_ || enable) && !scan_paused_for_watch_connect_ &&
                              !watch_connect_pending_ && !awaiting_internal_stock_cancel_evt_;
        if (want_real_scan != real_scan_enabled_ &&
            CountWatchQueuedCmdsLocked() >= kMaxWatchQueuedCmds) {
          QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrCommandDisallowed),
                                 /*is_adv_report=*/false, &work);
        } else {
          watch_scan_enabled_ = enable;
          if (want_real_scan == real_scan_enabled_) {
            if (!enable && stock_scan_enabled_ && watch_modified_scan_params_ &&
                !stock_last_scan_params_.empty() && real_scan_enabled_) {
              watch_modified_scan_params_ = false;
              std::vector<uint8_t> resume_cmd =
                      stock_last_scan_enable_.empty() ? BuildLeSetExtScanEnable(true)
                                                      : stock_last_scan_enable_;
              EnqueueCmdBundleLocked(
                      {
                              MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                             BuildLeSetExtScanEnable(false),
                                             InternalTag::kPauseScanForCmd),
                              MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanParams,
                                             stock_last_scan_params_,
                                             InternalTag::kRestoreStockScanParams),
                              MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                             std::move(resume_cmd),
                                             InternalTag::kResumeScanAfterCmd),
                      },
                      &work, /*queue_async_hal_tx=*/true, /*is_watch_origin=*/false);
            }
            QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess),
                                   /*is_adv_report=*/false, &work);
          } else {
            real_scan_enabled_ = want_real_scan;
            std::vector<PendingCmd> bundle;
            if (want_real_scan && !stock_has_random_addr_ && watch_has_random_addr_ &&
                !controller_has_watch_addr_) {
              controller_has_watch_addr_ = true;
              bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetRandomAddress,
                                              BuildLeSetRandomAddress(watch_random_addr_),
                                              InternalTag::kSetWatchRandomAddr));
            }
            // Sanitize Filter_Duplicates=0, Duration=0, Period=0 so Watch can never cause
            // hardware scan timeout or drop duplicates while Stock is scanning.
            bundle.push_back(
                    MakePendingCmd(CmdOwner::kWatch, opcode, BuildLeSetExtScanEnable(enable)));
            if (!want_real_scan && watch_modified_scan_params_ &&
                !stock_last_scan_params_.empty()) {
              watch_modified_scan_params_ = false;
              bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanParams,
                                              stock_last_scan_params_,
                                              InternalTag::kRestoreStockScanParams));
            }
            EnqueueCmdBundleLocked(std::move(bundle), &work, /*queue_async_hal_tx=*/true,
                                   /*is_watch_origin=*/true);
          }
        }
      }
    }
    // 6. Atomic Watch LE Extended Create Connection (0x2043) & Cancel (0x200E).
    else if (opcode == kOpLeExtCreateConnection) {
      if (!ValidateWatchExtCreateConnection(cmd)) {
        QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrInvalidParams),
                               /*is_adv_report=*/false, &work);
      } else if (watch_connect_pending_ || awaiting_internal_stock_cancel_evt_ ||
                 CountWatchQueuedCmdsLocked() >= kMaxWatchQueuedCmds) {
        QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      } else {
        watch_connect_pending_ = true;
        watch_connect_waiting_cleanup_evt_ = false;
        deferred_watch_connect_cmd_ = cmd;

        if (stock_connect_pending_ && !stock_connect_suspended_) {
          stock_connect_suspended_ = true;
          awaiting_internal_stock_cancel_evt_ = true;
          stock_cancelled_during_defer_ = false;
          EnqueueCmdLocked(MakePendingCmd(CmdOwner::kInternal, kOpLeCreateConnectionCancel,
                                          BuildLeCreateConnectionCancel(),
                                          InternalTag::kCancelStockConnForWatch),
                           &work, /*queue_async_hal_tx=*/true);
        } else {
          LaunchDeferredWatchConnectLocked(&work, /*queue_async_hal_tx=*/true);
        }
      }
    } else if (opcode == kOpLeCreateConnectionCancel) {
      if (!watch_connect_pending_) {
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      } else if (awaiting_internal_stock_cancel_evt_) {
        watch_connect_pending_ = false;
        watch_connect_waiting_cleanup_evt_ = false;
        deferred_watch_connect_cmd_.clear();
        QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrSuccess),
                               /*is_adv_report=*/false, &work);
        QueueWatchPacketLocked(kH4Event, BuildSyntheticLeEnhancedConnCompleteCancel(),
                               /*is_adv_report=*/false, &work);
      } else if (CountWatchQueuedCmdsLocked() >= kMaxWatchQueuedCmds) {
        QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrCommandDisallowed),
                               /*is_adv_report=*/false, &work);
      } else {
        EnqueueCmdLocked(MakePendingCmd(CmdOwner::kWatch, opcode, cmd), &work,
                         /*queue_async_hal_tx=*/true);
      }
    }
    // 7. Handle-gated per-connection commands (strictly verified against watch_conn_handles_).
    else if (bool handle_async = false; IsHandleGatedWatchOpcode(opcode, &handle_async)) {
      if (cmd.size() < 5) {
        QueueWatchPacketLocked(kH4Event,
                               handle_async ? BuildCommandStatus(opcode, kErrInvalidParams)
                                            : BuildCommandComplete(opcode, kErrInvalidParams),
                               /*is_adv_report=*/false, &work);
      } else {
        uint16_t handle = ReadLe16(cmd, 3) & 0x0FFF;
        if (watch_conn_handles_.count(handle) == 0) {
          log::warn("hci_mux: rejected Watch opcode 0x{:04x} for non-Watch handle=0x{:04x}",
                    opcode, handle);
          QueueWatchPacketLocked(kH4Event,
                                 handle_async ? BuildCommandStatus(opcode, kErrUnknownConnection)
                                              : BuildCommandComplete(opcode, kErrUnknownConnection),
                                 /*is_adv_report=*/false, &work);
        } else if (CountWatchQueuedCmdsLocked() >= kMaxWatchQueuedCmds) {
          QueueWatchPacketLocked(kH4Event, BuildCommandStatus(opcode, kErrCommandDisallowed),
                                 /*is_adv_report=*/false, &work);
        } else {
          EnqueueCmdLocked(MakePendingCmd(CmdOwner::kWatch, opcode, cmd), &work,
                           /*queue_async_hal_tx=*/true);
        }
      }
    }
    // 8. Fail closed for all other opcodes (vendor commands, BR/EDR, Filter Accept List, etc.).
    else {
      log::warn("hci_mux: blocked disallowed Watch HCI opcode=0x{:04x}", opcode);
      QueueWatchPacketLocked(kH4Event, BuildCommandComplete(opcode, kErrUnknownCommand),
                             /*is_adv_report=*/false, &work);
    }
  }
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/false);
}

bool HciBackendMux::HandleWatchAcl(const std::vector<uint8_t>& acl) {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_ || !watch_client_attached_) {
      return false;
    }
    if (acl.size() < 4) {
      log::warn("hci_mux: malformed Watch ACL header len={}; disconnecting", acl.size());
      return false;
    }
    uint16_t hdr = ReadLe16(acl, 0);
    uint16_t handle = hdr & 0x0FFF;
    uint8_t bc_flag = static_cast<uint8_t>((hdr >> 14) & 0x03);
    uint16_t data_len = ReadLe16(acl, 2);

    if (watch_conn_handles_.count(handle) == 0) {
      log::warn("hci_mux: dropped Watch TX ACL for non-Watch handle=0x{:04x}", handle);
      return true;
    }
    if (bc_flag != 0) {
      log::warn("hci_mux: rejected Watch TX ACL with non-zero bc_flag={}; disconnecting",
                bc_flag);
      return false;
    }
    if (real_le_pkt_len_ == 0 || watch_le_num_pkts_ == 0) {
      log::warn("hci_mux: rejected Watch TX ACL before LE buffer partition ready "
                "(pkt_len={} watch_pkts={}); disconnecting",
                real_le_pkt_len_, watch_le_num_pkts_);
      return false;
    }
    if (data_len == 0 || data_len > real_le_pkt_len_ || acl.size() != 4u + data_len) {
      log::warn("hci_mux: rejected Watch TX ACL with invalid len={} (max={}); "
                "disconnecting",
                data_len, real_le_pkt_len_);
      return false;
    }
    if (watch_acl_inflight_total_ >= watch_le_num_pkts_) {
      log::warn("hci_mux: Watch TX ACL credit overflow (inflight={} limit={}); "
                "disconnecting",
                watch_acl_inflight_total_, watch_le_num_pkts_);
      return false;
    }

    watch_acl_inflight_[handle] += 1;
    watch_acl_inflight_total_ += 1;
    QueueRealTxLocked(RealTxItem::Type::kAcl, acl, &work);
  }
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/false);
  return true;
}

void HciBackendMux::LaunchDeferredWatchConnectLocked(OutboundWork* work,
                                                              bool queue_async_hal_tx) {
  if (deferred_watch_connect_cmd_.empty() || !watch_connect_pending_) {
    return;
  }
  std::vector<PendingCmd> bundle;
  if (real_scan_enabled_) {
    real_scan_enabled_ = false;
    scan_paused_for_watch_connect_ = true;
    bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                    BuildLeSetExtScanEnable(false),
                                    InternalTag::kPauseScanForWatchConnect));
  }
  if (watch_has_random_addr_) {
    controller_has_watch_addr_ = true;
    bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetRandomAddress,
                                    BuildLeSetRandomAddress(watch_random_addr_),
                                    InternalTag::kSetWatchRandomAddr));
  }
  uint16_t opcode = ReadLe16(deferred_watch_connect_cmd_, 0);
  bundle.push_back(MakePendingCmd(CmdOwner::kWatch, opcode, std::move(deferred_watch_connect_cmd_)));
  deferred_watch_connect_cmd_.clear();
  EnqueueCmdBundleLocked(std::move(bundle), work, queue_async_hal_tx, /*is_watch_origin=*/true);
}

void HciBackendMux::ScheduleRestoreAfterWatchConnectLocked(OutboundWork* work,
                                                                    bool queue_async_hal_tx) {
  std::vector<PendingCmd> bundle;

  bool need_restore_addr =
          (controller_has_watch_addr_ || stock_random_addr_dirty_) && stock_has_random_addr_;
  bool need_restore_scan_params =
          (stock_scan_params_dirty_ || (!watch_scan_enabled_ && watch_modified_scan_params_)) &&
          !stock_last_scan_params_.empty();
  bool paused_for_restore = false;

  if (real_scan_enabled_ && (need_restore_addr || need_restore_scan_params)) {
    paused_for_restore = true;
    bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                    BuildLeSetExtScanEnable(false), InternalTag::kPauseScanForCmd));
  }

  // Step 1: Restore Stock random address while both scan & initiator are idle.
  if (controller_has_watch_addr_ || stock_random_addr_dirty_) {
    controller_has_watch_addr_ = false;
    stock_random_addr_dirty_ = false;
    if (stock_has_random_addr_) {
      bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetRandomAddress,
                                      BuildLeSetRandomAddress(stock_random_addr_),
                                      InternalTag::kRestoreStockRandomAddr));
    }
  }

  // Step 2: Restore Stock scan params (if dirty or Watch stopped scanning) and re-enable scan.
  if (need_restore_scan_params) {
    stock_scan_params_dirty_ = false;
    watch_modified_scan_params_ = false;
    bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanParams,
                                    stock_last_scan_params_, InternalTag::kRestoreStockScanParams));
  }

  bool want_real_scan = (stock_scan_enabled_ || watch_scan_enabled_);
  if (paused_for_restore) {
    scan_paused_for_watch_connect_ = false;
    std::vector<uint8_t> resume_cmd =
            (stock_scan_enabled_ && !watch_scan_enabled_ && !stock_last_scan_enable_.empty())
                    ? stock_last_scan_enable_
                    : BuildLeSetExtScanEnable(true);
    bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                    std::move(resume_cmd), InternalTag::kResumeScanAfterCmd));
  } else if (scan_paused_for_watch_connect_ || (want_real_scan && !real_scan_enabled_)) {
    scan_paused_for_watch_connect_ = false;
    if (want_real_scan) {
      real_scan_enabled_ = true;
      std::vector<uint8_t> scan_cmd =
              (!watch_scan_enabled_ && !stock_last_scan_enable_.empty())
                      ? stock_last_scan_enable_
                      : BuildLeSetExtScanEnable(true);
      bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                      std::move(scan_cmd),
                                      InternalTag::kRestoreScanAfterWatchConnect));
    }
  }

  // Step 3: Re-arm suspended Stock LE Create Connection if still pending.
  if (stock_connect_suspended_) {
    stock_connect_suspended_ = false;
    if (stock_connect_pending_ && !stock_last_create_conn_cmd_.empty()) {
      uint16_t opcode = ReadLe16(stock_last_create_conn_cmd_, 0);
      bundle.push_back(MakePendingCmd(CmdOwner::kInternal, opcode, stock_last_create_conn_cmd_,
                                      InternalTag::kRearmStockConnect));
    }
  }

  if (!bundle.empty()) {
    EnqueueCmdBundleLocked(std::move(bundle), work, queue_async_hal_tx, /*is_watch_origin=*/false);
  }
}

void HciBackendMux::CleanupWatchStateLocked(bool /*notify_watch*/, OutboundWork* work,
                                                     bool queue_async_hal_tx) {
  // Drop any unstarted Watch-origin queued commands so dead Watch traffic does not run after
  // reset or disconnect.
  cmd_queue_.erase(
          std::remove_if(cmd_queue_.begin(), cmd_queue_.end(),
                         [this](const PendingCmd& c) {
                           if (c.bundle_id != 0 && c.bundle_id == active_bundle_id_) {
                             return false;
                           }
                           return c.owner == CmdOwner::kWatch || c.is_watch_origin;
                         }),
          cmd_queue_.end());

  std::vector<PendingCmd> bundle;

  // 1. Cancel any active Watch connect attempt (guarded against duplicate cancels).
  if (watch_connect_pending_) {
    if (!deferred_watch_connect_cmd_.empty()) {
      deferred_watch_connect_cmd_.clear();
      watch_connect_pending_ = false;
      watch_connect_waiting_cleanup_evt_ = false;
    } else if (!watch_connect_waiting_cleanup_evt_) {
      watch_connect_waiting_cleanup_evt_ = true;
      bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeCreateConnectionCancel,
                                      BuildLeCreateConnectionCancel(),
                                      InternalTag::kCleanupCancelWatchConnect));
    }
  }

  // 2. Disable Watch scan; turn off real scan if Stock is not scanning, and restore Stock addr /
  //    scan params if modified.
  watch_scan_enabled_ = false;
  if (!watch_connect_pending_ && !awaiting_internal_stock_cancel_evt_) {
    bool want_real_scan = stock_scan_enabled_;
    bool need_restore_addr =
            (controller_has_watch_addr_ || stock_random_addr_dirty_) && stock_has_random_addr_;
    bool need_restore_scan_params =
            (watch_modified_scan_params_ || stock_scan_params_dirty_) &&
            !stock_last_scan_params_.empty();

    if (real_scan_enabled_ && !want_real_scan) {
      real_scan_enabled_ = false;
      bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                      BuildLeSetExtScanEnable(false)));
      if (need_restore_addr) {
        controller_has_watch_addr_ = false;
        stock_random_addr_dirty_ = false;
        bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetRandomAddress,
                                        BuildLeSetRandomAddress(stock_random_addr_),
                                        InternalTag::kRestoreStockRandomAddr));
      }
      if (need_restore_scan_params) {
        watch_modified_scan_params_ = false;
        stock_scan_params_dirty_ = false;
        bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanParams,
                                        stock_last_scan_params_,
                                        InternalTag::kRestoreStockScanParams));
      }
    } else if (need_restore_addr || need_restore_scan_params) {
      bool need_pause_resume = real_scan_enabled_;
      if (need_pause_resume) {
        bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                        BuildLeSetExtScanEnable(false),
                                        InternalTag::kPauseScanForCmd));
      }
      if (need_restore_addr) {
        controller_has_watch_addr_ = false;
        stock_random_addr_dirty_ = false;
        bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetRandomAddress,
                                        BuildLeSetRandomAddress(stock_random_addr_),
                                        InternalTag::kRestoreStockRandomAddr));
      }
      if (need_restore_scan_params) {
        watch_modified_scan_params_ = false;
        stock_scan_params_dirty_ = false;
        bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanParams,
                                        stock_last_scan_params_,
                                        InternalTag::kRestoreStockScanParams));
      }
      if (need_pause_resume) {
        std::vector<uint8_t> resume_cmd =
                stock_last_scan_enable_.empty() ? BuildLeSetExtScanEnable(true)
                                                : stock_last_scan_enable_;
        bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                        std::move(resume_cmd), InternalTag::kResumeScanAfterCmd));
      }
    }
  }

  // 3. Move lingering Watch handles to watch_cleanup_disconnect_handles_ and disconnect cleanly.
  for (uint16_t handle : watch_conn_handles_) {
    ReleaseWatchAclInflightForHandleLocked(handle);
    watch_cleanup_disconnect_handles_.insert(handle);
    bundle.push_back(MakePendingCmd(CmdOwner::kInternal, kOpDisconnect, BuildDisconnect(handle),
                                    InternalTag::kCleanupDisconnectWatch, handle));
  }
  watch_conn_handles_.clear();

  if (!bundle.empty()) {
    EnqueueCmdBundleLocked(std::move(bundle), work, queue_async_hal_tx, /*is_watch_origin=*/false);
  }
}

void HciBackendMux::OnRealInitComplete() {
  std::shared_ptr<HciBackendCallbacks> cb;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_) {
      return;
    }
    initialized_ = true;
    if (register_as_active_on_init_) {
      std::lock_guard<std::mutex> active_lock(g_active_mux_mu);
      g_active_mux = weak_from_this();
      g_active_mux_raw = this;
      registered_as_active_ = true;
    }
    StartIoThreadLocked();
    cb = stock_callbacks_;
  }
  if (cb) {
    cb->initializationComplete();
  }
}

void HciBackendMux::OnRealHciEvent(const std::vector<uint8_t>& packet) {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_) {
      return;
    }
    if (packet.size() < 2) {
      work.stock_events.push_back(packet);
    } else {
      uint8_t evt_code = packet[0];
      switch (evt_code) {
        case kEvtCommandComplete:
          HandleCommandCompleteOrStatusLocked(packet, /*is_status=*/false, &work);
          break;
        case kEvtCommandStatus:
          HandleCommandCompleteOrStatusLocked(packet, /*is_status=*/true, &work);
          break;
        case kEvtNumberOfCompletedPackets:
          HandleNumberOfCompletedPacketsLocked(packet, &work);
          break;
        case kEvtLeMeta:
          HandleLeMetaEventLocked(packet, &work);
          break;
        case kEvtConnectionComplete:
        case kEvtSyncConnectionComplete: {
          if (packet.size() >= 5 && packet[2] == kErrSuccess) {
            uint16_t handle = ReadLe16(packet, 3) & 0x0FFF;
            watch_conn_handles_.erase(handle);
            watch_cleanup_disconnect_handles_.erase(handle);
            ReleaseWatchAclInflightForHandleLocked(handle);
          }
          work.stock_events.push_back(packet);
          break;
        }
        case kEvtDisconnectionComplete: {
          if (packet.size() >= 6) {
            uint8_t status = packet[2];
            uint16_t handle = ReadLe16(packet, 3) & 0x0FFF;
            if (watch_conn_handles_.count(handle) > 0) {
              if (status == kErrSuccess) {
                watch_conn_handles_.erase(handle);
                ReleaseWatchAclInflightForHandleLocked(handle);
              }
              QueueWatchPacketLocked(kH4Event, packet, /*is_adv_report=*/false, &work);
              break;
            }
            if (watch_cleanup_disconnect_handles_.count(handle) > 0) {
              if (status == kErrSuccess) {
                watch_cleanup_disconnect_handles_.erase(handle);
                ReleaseWatchAclInflightForHandleLocked(handle);
              }
              break;
            }
          }
          work.stock_events.push_back(packet);
          break;
        }
        case kEvtEncryptionChangeV1:
        case kEvtEncryptionChangeV2:
        case kEvtEncryptionKeyRefreshComplete:
        case kEvtReadRemoteVersionComplete: {
          if (packet.size() >= 5) {
            uint16_t handle = ReadLe16(packet, 3) & 0x0FFF;
            if (watch_cleanup_disconnect_handles_.count(handle) > 0) {
              break;
            }
            if (watch_conn_handles_.count(handle) > 0) {
              QueueWatchPacketLocked(kH4Event, packet, /*is_adv_report=*/false, &work);
              break;
            }
          }
          work.stock_events.push_back(packet);
          break;
        }
        case kEvtHardwareError:
          work.stock_events.push_back(packet);
          QueueWatchPacketLocked(kH4Event, packet, /*is_adv_report=*/false, &work);
          break;
        default:
          work.stock_events.push_back(packet);
          break;
      }
    }
  }
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/false);
}

void HciBackendMux::HandleCommandCompleteOrStatusLocked(const std::vector<uint8_t>& packet,
                                                                 bool is_status,
                                                                 OutboundWork* work) {
  if ((!is_status && packet.size() < 5) || (is_status && packet.size() < 6)) {
    work->stock_events.push_back(packet);
    return;
  }
  uint16_t opcode = is_status ? ReadLe16(packet, 4) : ReadLe16(packet, 3);
  uint8_t status = is_status ? packet[2] : (packet.size() >= 6 ? packet[5] : kErrSuccess);

  if (opcode == 0x0000) {
    work->stock_events.push_back(packet);
    return;
  }

  CmdOwner owner = CmdOwner::kStock;
  InternalTag tag = InternalTag::kNone;
  uint16_t target_handle = 0;
  bool intended_scan_enable = false;
  if (inflight_owner_ != CmdOwner::kNone && inflight_opcode_ == opcode) {
    owner = inflight_owner_;
    tag = inflight_tag_;
    target_handle = inflight_target_handle_;
    intended_scan_enable = inflight_intended_scan_enable_;
    inflight_owner_ = CmdOwner::kNone;
    inflight_opcode_ = 0;
    inflight_tag_ = InternalTag::kNone;
    inflight_target_handle_ = 0;
    inflight_intended_scan_enable_ = false;
  } else if (inflight_owner_ != CmdOwner::kNone) {
    log::warn("hci_mux: unexpected {} opcode=0x{:04x} while waiting for 0x{:04x}",
              is_status ? "CommandStatus" : "CommandComplete", opcode, inflight_opcode_);
  }

  if (!is_status && opcode == kOpLeSetExtScanEnable) {
    if (tag == InternalTag::kPauseScanForCmd) {
      // Transient pause inside an atomic bundle; steady-state real_scan_enabled_ is finalized
      // when kResumeScanAfterCmd executes or is skipped.
    } else if (status == kErrSuccess) {
      real_scan_enabled_ = intended_scan_enable;
    } else {
      if (intended_scan_enable) {
        real_scan_enabled_ = false;
      } else if (status == kErrCommandDisallowed) {
        real_scan_enabled_ = false;
      } else {
        real_scan_enabled_ = true;
      }
    }
  }

  if (owner == CmdOwner::kStock) {
    std::vector<uint8_t> delivered = packet;
    if (!is_status && delivered.size() >= 3 && delivered[2] == 0) {
      delivered[2] = 1;
    } else if (is_status && delivered.size() >= 4 && delivered[3] == 0) {
      delivered[3] = 1;
    }

    if (!is_status && status == kErrSuccess) {
      if (opcode == kOpReadBdAddr && delivered.size() >= 12) {
        std::memcpy(bd_addr_.data(), delivered.data() + 6, 6);
        has_bd_addr_ = true;
      } else if (opcode == kOpReadBufferSize && delivered.size() >= 13) {
        real_acl_pkt_len_ = ReadLe16(delivered, 6);
        real_sco_pkt_len_ = delivered[8];
        real_acl_num_pkts_ = ReadLe16(delivered, 9);
        real_sco_num_pkts_ = ReadLe16(delivered, 11);
        if (le_using_shared_acl_buffer_ && real_acl_num_pkts_ >= 6) {
          watch_le_num_pkts_ = ComputeWatchLeReservation(
                  static_cast<uint8_t>(std::min<uint16_t>(real_acl_num_pkts_, 255)));
          if (watch_le_num_pkts_ > 0 && real_acl_num_pkts_ > watch_le_num_pkts_) {
            uint16_t stock_acl = real_acl_num_pkts_ - watch_le_num_pkts_;
            delivered[9] = static_cast<uint8_t>(stock_acl & 0xFF);
            delivered[10] = static_cast<uint8_t>((stock_acl >> 8) & 0xFF);
            if (real_le_pkt_len_ == 0) {
              real_le_pkt_len_ = real_acl_pkt_len_;
            }
            log::info(
                    "hci_mux: partitioned shared ACL buffers total={} stock={} watch={} "
                    "pkt_len={}",
                    real_acl_num_pkts_, stock_acl, watch_le_num_pkts_, real_le_pkt_len_);
          }
        }
      } else if ((opcode == kOpLeReadBufferSizeV1 || opcode == kOpLeReadBufferSizeV2) &&
                 delivered.size() >= 9) {
        real_le_pkt_len_ = ReadLe16(delivered, 6);
        real_le_num_pkts_ = delivered[8];
        if (real_le_num_pkts_ == 0) {
          le_using_shared_acl_buffer_ = true;
          if (real_acl_num_pkts_ >= 6) {
            watch_le_num_pkts_ = ComputeWatchLeReservation(
                    static_cast<uint8_t>(std::min<uint16_t>(real_acl_num_pkts_, 255)));
            if (real_le_pkt_len_ == 0) {
              real_le_pkt_len_ = real_acl_pkt_len_;
            }
          } else {
            watch_le_num_pkts_ = 0;
          }
        } else {
          le_using_shared_acl_buffer_ = false;
          watch_le_num_pkts_ = ComputeWatchLeReservation(real_le_num_pkts_);
          if (watch_le_num_pkts_ > 0 && real_le_num_pkts_ > watch_le_num_pkts_) {
            delivered[8] = static_cast<uint8_t>(real_le_num_pkts_ - watch_le_num_pkts_);
            log::info(
                    "hci_mux: partitioned LE ACL buffers total={} stock={} watch={} "
                    "pkt_len={}",
                    real_le_num_pkts_, delivered[8], watch_le_num_pkts_, real_le_pkt_len_);
          }
        }
      }
    }

    if (is_status && status != kErrSuccess &&
        (opcode == kOpLeExtCreateConnection || opcode == kOpLeCreateConnection)) {
      stock_connect_pending_ = false;
    }
    work->stock_events.push_back(std::move(delivered));
  } else if (owner == CmdOwner::kWatch) {
    if (!is_status && status == kErrSuccess && opcode == kOpReadBdAddr && packet.size() >= 12) {
      std::memcpy(bd_addr_.data(), packet.data() + 6, 6);
      has_bd_addr_ = true;
    }
    if (is_status && status != kErrSuccess && opcode == kOpLeExtCreateConnection) {
      watch_connect_pending_ = false;
      watch_connect_waiting_cleanup_evt_ = false;
      cmd_queue_.erase(
              std::remove_if(cmd_queue_.begin(), cmd_queue_.end(),
                             [](const PendingCmd& c) {
                               return c.owner == CmdOwner::kInternal &&
                                      c.tag == InternalTag::kCleanupCancelWatchConnect;
                             }),
              cmd_queue_.end());
      ScheduleRestoreAfterWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
    }
    QueueWatchPacketLocked(kH4Event, packet, /*is_adv_report=*/false, work);
  } else if (owner == CmdOwner::kInternal) {
    if (tag == InternalTag::kCancelStockConnForWatch && !is_status && status != kErrSuccess) {
      awaiting_internal_stock_cancel_evt_ = false;
      stock_cancelled_during_defer_ = false;
      stock_connect_suspended_ = false;
      stock_connect_pending_ = false;
      if (watch_connect_pending_) {
        LaunchDeferredWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
      } else {
        ScheduleRestoreAfterWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
      }
    } else if (tag == InternalTag::kCleanupCancelWatchConnect && !is_status &&
               status != kErrSuccess) {
      watch_connect_pending_ = false;
      watch_connect_waiting_cleanup_evt_ = false;
      ScheduleRestoreAfterWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
    } else if (tag == InternalTag::kCleanupDisconnectWatch && status != kErrSuccess) {
      log::warn("hci_mux: internal disconnect failed for handle=0x{:04x} status=0x{:02x}; "
                "releasing cleanup handle",
                target_handle, status);
      watch_cleanup_disconnect_handles_.erase(target_handle);
      ReleaseWatchAclInflightForHandleLocked(target_handle);
    }
  }

  PumpNextCmdLocked(work, /*queue_async_hal_tx=*/true);
}

void HciBackendMux::HandleLeMetaEventLocked(const std::vector<uint8_t>& packet,
                                                     OutboundWork* work) {
  if (packet.size() < 3) {
    work->stock_events.push_back(packet);
    return;
  }
  uint8_t subevent = packet[2];

  switch (subevent) {
    case kLeSubAdvReport:
    case kLeSubExtAdvReport:
      if (stock_scan_enabled_) {
        work->stock_events.push_back(packet);
      }
      if (watch_scan_enabled_) {
        QueueWatchPacketLocked(kH4Event, packet, /*is_adv_report=*/true, work);
      }
      return;

    case kLeSubScanTimeout: {
      real_scan_enabled_ = false;
      if ((stock_scan_enabled_ || watch_scan_enabled_) && !watch_connect_pending_ &&
          !scan_paused_for_watch_connect_ && !awaiting_internal_stock_cancel_evt_) {
        std::vector<uint8_t> resume_cmd =
                (stock_scan_enabled_ && !watch_scan_enabled_ && !stock_last_scan_enable_.empty())
                        ? stock_last_scan_enable_
                        : BuildLeSetExtScanEnable(true);
        real_scan_enabled_ = true;
        EnqueueCmdLocked(MakePendingCmd(CmdOwner::kInternal, kOpLeSetExtScanEnable,
                                        std::move(resume_cmd), InternalTag::kResumeScanAfterCmd),
                         work, /*queue_async_hal_tx=*/true);
      }
      return;
    }

    case kLeSubConnComplete:
    case kLeSubEnhancedConnComplete:
    case kLeSubEnhancedConnCompleteV2: {
      if (packet.size() < 7) {
        work->stock_events.push_back(packet);
        return;
      }
      uint8_t status = packet[3];
      uint16_t handle = ReadLe16(packet, 4) & 0x0FFF;
      uint8_t role = packet[6];

      // 1. Incoming Peripheral connection (role == 0x01) on a Stock advertising set always goes
      //    to Stock even if Watch is concurrently initiating a Central connection.
      if (status == kErrSuccess && role == 0x01) {
        watch_conn_handles_.erase(handle);
        watch_cleanup_disconnect_handles_.erase(handle);
        ReleaseWatchAclInflightForHandleLocked(handle);
        work->stock_events.push_back(packet);
        return;
      }

      // 2. Internal cancellation of Stock auto-connect to make room for Watch connect.
      if (awaiting_internal_stock_cancel_evt_) {
        awaiting_internal_stock_cancel_evt_ = false;
        bool stock_already_cancelled = stock_cancelled_during_defer_;
        stock_cancelled_during_defer_ = false;
        if (status == kErrUnknownConnection) {
          if (watch_connect_pending_) {
            LaunchDeferredWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
          } else {
            ScheduleRestoreAfterWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
          }
          return;
        }
        if (stock_already_cancelled) {
          // Stock already received a synthetic cancel while our internal cancel was in flight.
          // If the controller raced and established a handle anyway, disconnect it internally.
          if (status == kErrSuccess) {
            watch_cleanup_disconnect_handles_.insert(handle);
            EnqueueCmdLocked(MakePendingCmd(CmdOwner::kInternal, kOpDisconnect,
                                            BuildDisconnect(handle),
                                            InternalTag::kCleanupDisconnectWatch, handle),
                             work, /*queue_async_hal_tx=*/true);
          }
        } else {
          stock_connect_pending_ = false;
          stock_connect_suspended_ = false;
          if (status == kErrSuccess) {
            watch_conn_handles_.erase(handle);
            watch_cleanup_disconnect_handles_.erase(handle);
            ReleaseWatchAclInflightForHandleLocked(handle);
          }
          work->stock_events.push_back(packet);
        }
        if (watch_connect_pending_) {
          LaunchDeferredWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
        } else {
          ScheduleRestoreAfterWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
        }
        return;
      }

      // 3. Watch Central connection completion or cancellation.
      if (watch_connect_pending_) {
        watch_connect_pending_ = false;
        if (watch_connect_waiting_cleanup_evt_) {
          watch_connect_waiting_cleanup_evt_ = false;
          if (status == kErrSuccess) {
            watch_cleanup_disconnect_handles_.insert(handle);
            EnqueueCmdLocked(MakePendingCmd(CmdOwner::kInternal, kOpDisconnect,
                                            BuildDisconnect(handle),
                                            InternalTag::kCleanupDisconnectWatch, handle),
                             work, /*queue_async_hal_tx=*/true);
          }
          ScheduleRestoreAfterWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
          return;
        }
        if (status == kErrSuccess) {
          watch_cleanup_disconnect_handles_.erase(handle);
          ReleaseWatchAclInflightForHandleLocked(handle);
          watch_conn_handles_.insert(handle);
        }
        QueueWatchPacketLocked(kH4Event, packet, /*is_adv_report=*/false, work);
        ScheduleRestoreAfterWatchConnectLocked(work, /*queue_async_hal_tx=*/true);
        return;
      }

      // 4. Normal Stock Central connection completion.
      stock_connect_pending_ = false;
      stock_connect_suspended_ = false;
      if (status == kErrSuccess) {
        watch_conn_handles_.erase(handle);
        watch_cleanup_disconnect_handles_.erase(handle);
        ReleaseWatchAclInflightForHandleLocked(handle);
      }
      work->stock_events.push_back(packet);
      return;
    }

    case kLeSubConnUpdateComplete:
    case kLeSubReadRemoteFeaturesComplete:
    case kLeSubPhyUpdateComplete: {
      if (packet.size() >= 6) {
        uint16_t handle = ReadLe16(packet, 4) & 0x0FFF;
        if (watch_cleanup_disconnect_handles_.count(handle) > 0) {
          return;
        }
        if (watch_conn_handles_.count(handle) > 0) {
          QueueWatchPacketLocked(kH4Event, packet, /*is_adv_report=*/false, work);
          return;
        }
      }
      work->stock_events.push_back(packet);
      return;
    }

    case kLeSubLtkRequest:
    case kLeSubRemoteConnParamReq:
    case kLeSubDataLengthChange:
    case kLeSubChannelSelectionAlg: {
      if (packet.size() >= 5) {
        uint16_t handle = ReadLe16(packet, 3) & 0x0FFF;
        if (watch_cleanup_disconnect_handles_.count(handle) > 0) {
          return;
        }
        if (watch_conn_handles_.count(handle) > 0) {
          QueueWatchPacketLocked(kH4Event, packet, /*is_adv_report=*/false, work);
          return;
        }
      }
      work->stock_events.push_back(packet);
      return;
    }

    default:
      work->stock_events.push_back(packet);
      return;
  }
}

void HciBackendMux::HandleNumberOfCompletedPacketsLocked(
        const std::vector<uint8_t>& packet, OutboundWork* work) {
  if (packet.size() < 3) {
    work->stock_events.push_back(packet);
    return;
  }
  uint8_t count = packet[2];
  if (count > kMaxNumCompletedPacketsHandles ||
      packet.size() < 3u + static_cast<size_t>(count) * 4u) {
    log::warn("hci_mux: rejected malformed Number_Of_Completed_Packets count={} len={}",
              count, packet.size());
    return;
  }

  std::vector<uint8_t> stock_entries;
  std::vector<uint8_t> watch_entries;
  uint8_t stock_count = 0;
  uint8_t watch_count = 0;

  for (uint8_t i = 0; i < count; ++i) {
    size_t off = 3 + static_cast<size_t>(i) * 4;
    uint16_t handle = ReadLe16(packet, off) & 0x0FFF;
    uint16_t completed = ReadLe16(packet, off + 2);
    bool in_watch = (watch_conn_handles_.count(handle) > 0);
    bool in_cleanup = (watch_cleanup_disconnect_handles_.count(handle) > 0);
    if (in_watch || in_cleanup) {
      auto it = watch_acl_inflight_.find(handle);
      if (it != watch_acl_inflight_.end()) {
        uint16_t dec = std::min(it->second, completed);
        it->second -= dec;
        watch_acl_inflight_total_ =
                (watch_acl_inflight_total_ >= dec) ? (watch_acl_inflight_total_ - dec) : 0;
        if (it->second == 0) {
          watch_acl_inflight_.erase(it);
        }
      }
      if (in_watch && !in_cleanup) {
        watch_entries.insert(watch_entries.end(), packet.begin() + off, packet.begin() + off + 4);
        ++watch_count;
      }
    } else {
      stock_entries.insert(stock_entries.end(), packet.begin() + off, packet.begin() + off + 4);
      ++stock_count;
    }
  }

  if (stock_count > 0) {
    std::vector<uint8_t> stock_evt;
    stock_evt.reserve(3 + stock_entries.size());
    stock_evt.push_back(kEvtNumberOfCompletedPackets);
    stock_evt.push_back(static_cast<uint8_t>(1 + stock_count * 4));
    stock_evt.push_back(stock_count);
    stock_evt.insert(stock_evt.end(), stock_entries.begin(), stock_entries.end());
    work->stock_events.push_back(std::move(stock_evt));
  }
  if (watch_count > 0) {
    std::vector<uint8_t> watch_evt;
    watch_evt.reserve(3 + watch_entries.size());
    watch_evt.push_back(kEvtNumberOfCompletedPackets);
    watch_evt.push_back(static_cast<uint8_t>(1 + watch_count * 4));
    watch_evt.push_back(watch_count);
    watch_evt.insert(watch_evt.end(), watch_entries.begin(), watch_entries.end());
    QueueWatchPacketLocked(kH4Event, watch_evt, /*is_adv_report=*/false, work);
  }
}

void HciBackendMux::OnRealAclData(const std::vector<uint8_t>& packet) {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_) {
      return;
    }
    if (packet.size() >= 2) {
      uint16_t handle = ReadLe16(packet, 0) & 0x0FFF;
      if (watch_cleanup_disconnect_handles_.count(handle) > 0) {
        // Handle is being torn down internally; drop residual RX ACL.
      } else if (watch_conn_handles_.count(handle) > 0) {
        QueueWatchPacketLocked(kH4Acl, packet, /*is_adv_report=*/false, &work);
      } else {
        work.stock_acls.push_back(packet);
      }
    } else {
      work.stock_acls.push_back(packet);
    }
  }
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/false);
}

void HciBackendMux::OnRealScoData(const std::vector<uint8_t>& packet) {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_) {
      return;
    }
  }
  work.stock_scos.push_back(packet);
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/false);
}

void HciBackendMux::OnRealIsoData(const std::vector<uint8_t>& packet) {
  OutboundWork work;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_requested_) {
      return;
    }
  }
  work.stock_isos.push_back(packet);
  ExecuteOutbound(std::move(work), /*allow_direct_hal_tx=*/false);
}

uint16_t HciBackendMux::ReadLe16(const std::vector<uint8_t>& buf, size_t offset) {
  return static_cast<uint16_t>(buf[offset]) | (static_cast<uint16_t>(buf[offset + 1]) << 8);
}

uint8_t HciBackendMux::ComputeWatchLeReservation(uint8_t total_le_packets) {
  if (total_le_packets >= 12) {
    return 5;
  }
  if (total_le_packets >= 6) {
    return static_cast<uint8_t>(std::max<int>(2, total_le_packets / 3));
  }
  if (total_le_packets >= 2) {
    return 1;
  }
  return 0;
}

std::vector<uint8_t> HciBackendMux::BuildCommandComplete(
        uint16_t opcode, uint8_t status, const std::vector<uint8_t>& extra_params) {
  std::vector<uint8_t> evt;
  evt.reserve(6 + extra_params.size());
  evt.push_back(kEvtCommandComplete);
  evt.push_back(static_cast<uint8_t>(4 + extra_params.size()));
  evt.push_back(0x01);
  evt.push_back(static_cast<uint8_t>(opcode & 0xFF));
  evt.push_back(static_cast<uint8_t>((opcode >> 8) & 0xFF));
  evt.push_back(status);
  evt.insert(evt.end(), extra_params.begin(), extra_params.end());
  return evt;
}

std::vector<uint8_t> HciBackendMux::BuildCommandStatus(uint16_t opcode, uint8_t status) {
  return {
          kEvtCommandStatus,
          0x04,
          status,
          0x01,
          static_cast<uint8_t>(opcode & 0xFF),
          static_cast<uint8_t>((opcode >> 8) & 0xFF),
  };
}

std::vector<uint8_t> HciBackendMux::BuildLeSetExtScanEnable(bool enable) {
  return {
          static_cast<uint8_t>(kOpLeSetExtScanEnable & 0xFF),
          static_cast<uint8_t>((kOpLeSetExtScanEnable >> 8) & 0xFF),
          0x06,
          static_cast<uint8_t>(enable ? 0x01 : 0x00),
          0x00,
          0x00, 0x00,
          0x00, 0x00,
  };
}

std::vector<uint8_t> HciBackendMux::BuildLeSetRandomAddress(
        const std::array<uint8_t, 6>& addr) {
  std::vector<uint8_t> cmd = {
          static_cast<uint8_t>(kOpLeSetRandomAddress & 0xFF),
          static_cast<uint8_t>((kOpLeSetRandomAddress >> 8) & 0xFF),
          0x06,
  };
  cmd.insert(cmd.end(), addr.begin(), addr.end());
  return cmd;
}

std::vector<uint8_t> HciBackendMux::BuildLeCreateConnectionCancel() {
  return {
          static_cast<uint8_t>(kOpLeCreateConnectionCancel & 0xFF),
          static_cast<uint8_t>((kOpLeCreateConnectionCancel >> 8) & 0xFF),
          0x00,
  };
}

std::vector<uint8_t> HciBackendMux::BuildDisconnect(uint16_t handle, uint8_t reason) {
  return {
          static_cast<uint8_t>(kOpDisconnect & 0xFF),
          static_cast<uint8_t>((kOpDisconnect >> 8) & 0xFF),
          0x03,
          static_cast<uint8_t>(handle & 0xFF),
          static_cast<uint8_t>((handle >> 8) & 0x0F),
          reason,
  };
}

std::vector<uint8_t> HciBackendMux::BuildSyntheticLeEnhancedConnCompleteCancel() {
  std::vector<uint8_t> evt(33, 0x00);
  evt[0] = kEvtLeMeta;
  evt[1] = 31;
  evt[2] = kLeSubEnhancedConnComplete;
  evt[3] = kErrUnknownConnection;
  return evt;
}

}  // namespace bluetooth::hal

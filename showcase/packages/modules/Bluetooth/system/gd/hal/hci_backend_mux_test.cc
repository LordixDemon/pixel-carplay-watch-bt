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

#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace bluetooth::hal {
namespace {

constexpr uint8_t kH4Cmd = 0x01;
constexpr uint8_t kH4Acl = 0x02;
constexpr uint8_t kH4Evt = 0x04;

thread_local int g_in_hal_callback_depth = 0;

uint16_t Le16(const std::vector<uint8_t>& v, size_t off) {
  return static_cast<uint16_t>(v[off]) | (static_cast<uint16_t>(v[off + 1]) << 8);
}

std::vector<uint8_t> MakeCmd(uint16_t op, const std::vector<uint8_t>& params = {}) {
  std::vector<uint8_t> out = {
          static_cast<uint8_t>(op & 0xFF),
          static_cast<uint8_t>((op >> 8) & 0xFF),
          static_cast<uint8_t>(params.size()),
  };
  out.insert(out.end(), params.begin(), params.end());
  return out;
}

std::vector<uint8_t> MakeExtCreateConn(uint8_t filter_policy, uint8_t own_addr_type,
                                       uint8_t peer_addr_type,
                                       const std::array<uint8_t, 6>& peer_addr,
                                       uint8_t initiating_phys = 0x01) {
  std::vector<uint8_t> params = {
          filter_policy,
          own_addr_type,
          peer_addr_type,
          peer_addr[0],
          peer_addr[1],
          peer_addr[2],
          peer_addr[3],
          peer_addr[4],
          peer_addr[5],
          initiating_phys,
  };
  for (int bit = 0; bit < 3; ++bit) {
    if (initiating_phys & (1u << bit)) {
      // 16 bytes of LE PHY connection parameters.
      std::vector<uint8_t> phy_params = {
              0x60, 0x00,  // Scan_Interval
              0x30, 0x00,  // Scan_Window
              0x18, 0x00,  // Conn_Interval_Min
              0x28, 0x00,  // Conn_Interval_Max
              0x00, 0x00,  // Max_Latency
              0xC8, 0x00,  // Supervision_Timeout
              0x00, 0x00,  // Min_CE_Length
              0x00, 0x00,  // Max_CE_Length
      };
      params.insert(params.end(), phy_params.begin(), phy_params.end());
    }
  }
  return MakeCmd(0x2043, params);
}

std::vector<uint8_t> MakeCmdComplete(uint16_t op, uint8_t status,
                                     const std::vector<uint8_t>& extra = {}) {
  std::vector<uint8_t> evt = {
          0x0E,
          static_cast<uint8_t>(4 + extra.size()),
          0x01,
          static_cast<uint8_t>(op & 0xFF),
          static_cast<uint8_t>((op >> 8) & 0xFF),
          status,
  };
  evt.insert(evt.end(), extra.begin(), extra.end());
  return evt;
}

std::vector<uint8_t> MakeCmdStatus(uint16_t op, uint8_t status) {
  return {
          0x0F,
          0x04,
          status,
          0x01,
          static_cast<uint8_t>(op & 0xFF),
          static_cast<uint8_t>((op >> 8) & 0xFF),
  };
}

std::vector<uint8_t> MakeLeEnhancedConnComplete(uint8_t status, uint16_t handle, uint8_t role) {
  std::vector<uint8_t> evt(33, 0x00);
  evt[0] = 0x3E;
  evt[1] = 31;
  evt[2] = 0x0A;
  evt[3] = status;
  evt[4] = static_cast<uint8_t>(handle & 0xFF);
  evt[5] = static_cast<uint8_t>((handle >> 8) & 0x0F);
  evt[6] = role;
  return evt;
}

std::vector<uint8_t> MakeExtAdvReport(uint8_t tag_byte) {
  return {0x3E, 0x06, 0x0D, 0x01, 0x13, 0x00, 0x01, tag_byte};
}

std::vector<uint8_t> MakeAcl(uint16_t handle, const std::vector<uint8_t>& payload,
                             uint8_t flags_nibble = 0x02) {
  std::vector<uint8_t> acl = {
          static_cast<uint8_t>(handle & 0xFF),
          static_cast<uint8_t>(((handle >> 8) & 0x0F) | ((flags_nibble & 0x0F) << 4)),
          static_cast<uint8_t>(payload.size() & 0xFF),
          static_cast<uint8_t>((payload.size() >> 8) & 0xFF),
  };
  acl.insert(acl.end(), payload.begin(), payload.end());
  return acl;
}

bool WriteAll(int fd, const uint8_t* data, size_t len) {
  size_t written = 0;
  while (written < len) {
    ssize_t n = send(fd, data + written, len - written, MSG_NOSIGNAL);
    if (n <= 0) {
      return false;
    }
    written += static_cast<size_t>(n);
  }
  return true;
}

bool SendWatchH4(int fd, uint8_t type, const std::vector<uint8_t>& payload) {
  std::vector<uint8_t> frame;
  frame.reserve(1 + payload.size());
  frame.push_back(type);
  frame.insert(frame.end(), payload.begin(), payload.end());
  return WriteAll(fd, frame.data(), frame.size());
}

bool ReadExactTimeout(int fd, uint8_t* dst, size_t len, int timeout_ms) {
  size_t got = 0;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (got < len) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return false;
    }
    int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    struct pollfd pfd = {fd, POLLIN, 0};
    int rc = poll(&pfd, 1, std::max(1, rem));
    if (rc <= 0) {
      return false;
    }
    ssize_t n = recv(fd, dst + got, len - got, 0);
    if (n <= 0) {
      return false;
    }
    got += static_cast<size_t>(n);
  }
  return true;
}

bool WaitForSocketEof(int fd, int timeout_ms = 2000) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  uint8_t buf[256];
  while (true) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return false;
    }
    int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    struct pollfd pfd = {fd, POLLIN, 0};
    int rc = poll(&pfd, 1, std::max(1, rem));
    if (rc <= 0) {
      return false;
    }
    ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n == 0) {
      return true;
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      return true;
    }
  }
}

bool RecvWatchH4(int fd, uint8_t* out_type, std::vector<uint8_t>* out_payload,
                 int timeout_ms = 2000) {
  uint8_t type = 0;
  if (!ReadExactTimeout(fd, &type, 1, timeout_ms)) {
    return false;
  }
  *out_type = type;
  if (type == kH4Evt) {
    uint8_t hdr[2];
    if (!ReadExactTimeout(fd, hdr, 2, timeout_ms)) {
      return false;
    }
    out_payload->resize(2 + hdr[1]);
    (*out_payload)[0] = hdr[0];
    (*out_payload)[1] = hdr[1];
    if (hdr[1] > 0 && !ReadExactTimeout(fd, out_payload->data() + 2, hdr[1], timeout_ms)) {
      return false;
    }
    return true;
  }
  if (type == kH4Acl) {
    uint8_t hdr[4];
    if (!ReadExactTimeout(fd, hdr, 4, timeout_ms)) {
      return false;
    }
    uint16_t dlen = static_cast<uint16_t>(hdr[2]) | (static_cast<uint16_t>(hdr[3]) << 8);
    out_payload->resize(4 + dlen);
    std::copy(hdr, hdr + 4, out_payload->begin());
    if (dlen > 0 && !ReadExactTimeout(fd, out_payload->data() + 4, dlen, timeout_ms)) {
      return false;
    }
    return true;
  }
  return false;
}

class FakeHciBackend : public HciBackend {
public:
  void initialize(std::shared_ptr<HciBackendCallbacks> cb) override {
    cb_ = std::move(cb);
    if (!defer_init_complete_) {
      CompleteInit();
    }
  }

  void CompleteInit() {
    ++g_in_hal_callback_depth;
    cb_->initializationComplete();
    --g_in_hal_callback_depth;
  }

  void sendHciCommand(const std::vector<uint8_t>& cmd) override {
    if (g_in_hal_callback_depth > 0) {
      reentrant_calls_.fetch_add(1);
    }
    std::vector<std::vector<uint8_t>> auto_events;
    {
      std::lock_guard<std::mutex> lock(mu_);
      sent_cmds_.push_back(cmd);
      if (auto_respond_ && cmd.size() >= 3) {
        uint16_t op = Le16(cmd, 0);
        if (op == 0x2043 || op == 0x200D || op == 0x0406 || op == 0x2019 || op == 0x2032) {
          if (op == 0x0406 && fail_disconnect_) {
            auto_events.push_back(MakeCmdStatus(op, 0x02));
          } else {
            auto_events.push_back(MakeCmdStatus(op, 0x00));
            if (op == 0x0406 && cmd.size() >= 5 && auto_disconnect_event_) {
              uint16_t h = Le16(cmd, 3) & 0x0FFF;
              auto_events.push_back({0x05, 0x04, 0x00, static_cast<uint8_t>(h & 0xFF),
                                     static_cast<uint8_t>((h >> 8) & 0x0F), 0x16});
            }
          }
        } else if (op == 0x200E) {
          auto_events.push_back(MakeCmdComplete(op, 0x00));
          if (auto_cancel_conn_event_) {
            auto_events.push_back(MakeLeEnhancedConnComplete(0x02, 0x0000, 0x00));
          }
        } else if (op == 0x2060) {
          // Simulate BCM4389: LE pkt len = 251 (0x00FB), 15 LE packets, ISO len = 968, 24 ISO pkts
          auto_events.push_back(MakeCmdComplete(op, 0x00, {0xFB, 0x00, 15, 0xC8, 0x03, 24}));
        } else if (op == 0x1005) {
          // Simulate BCM4389: ACL len = 1021, SCO len = 60, 12 ACL pkts, 1 SCO pkt
          auto_events.push_back(MakeCmdComplete(op, 0x00, {0xFD, 0x03, 60, 12, 0x00, 1, 0x00}));
        } else if (op == 0x1009) {
          auto_events.push_back(MakeCmdComplete(op, 0x00, {0x2E, 0x2C, 0x44, 0x33, 0x22, 0x11}));
        } else if (op == 0x2003) {
          auto_events.push_back(
                  MakeCmdComplete(op, 0x00, {0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
        } else {
          auto_events.push_back(MakeCmdComplete(op, 0x00));
        }
      }
      cv_.notify_all();
    }
    for (const auto& evt : auto_events) {
      InjectEvent(evt);
    }
  }

  void sendAclData(const std::vector<uint8_t>& acl) override {
    if (g_in_hal_callback_depth > 0) {
      reentrant_calls_.fetch_add(1);
    }
    std::lock_guard<std::mutex> lock(mu_);
    sent_acls_.push_back(acl);
    cv_.notify_all();
  }

  void sendScoData(const std::vector<uint8_t>&) override {}
  void sendIsoData(const std::vector<uint8_t>&) override {}

  void InjectEvent(const std::vector<uint8_t>& evt) {
    ++g_in_hal_callback_depth;
    cb_->hciEventReceived(evt);
    --g_in_hal_callback_depth;
  }

  void InjectAcl(const std::vector<uint8_t>& acl) {
    ++g_in_hal_callback_depth;
    cb_->aclDataReceived(acl);
    --g_in_hal_callback_depth;
  }

  bool WaitForCmdCount(size_t expected, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return sent_cmds_.size() >= expected; });
  }

  bool WaitForOpcode(uint16_t opcode, size_t start_index = 0, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
      for (size_t i = start_index; i < sent_cmds_.size(); ++i) {
        if (sent_cmds_[i].size() >= 2 && Le16(sent_cmds_[i], 0) == opcode) {
          return true;
        }
      }
      return false;
    });
  }

  bool WaitForAclCount(size_t expected, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return sent_acls_.size() >= expected; });
  }

  std::vector<std::vector<uint8_t>> SentCmds() {
    std::lock_guard<std::mutex> lock(mu_);
    return sent_cmds_;
  }

  std::vector<std::vector<uint8_t>> SentAcls() {
    std::lock_guard<std::mutex> lock(mu_);
    return sent_acls_;
  }

  void ClearRecorded() {
    std::lock_guard<std::mutex> lock(mu_);
    sent_cmds_.clear();
    sent_acls_.clear();
  }

  int ReentrantCallCount() const { return reentrant_calls_.load(); }

  bool defer_init_complete_ = false;
  bool auto_respond_ = true;
  bool auto_cancel_conn_event_ = true;
  bool auto_disconnect_event_ = true;
  bool fail_disconnect_ = false;

private:
  std::shared_ptr<HciBackendCallbacks> cb_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::vector<uint8_t>> sent_cmds_;
  std::vector<std::vector<uint8_t>> sent_acls_;
  std::atomic<int> reentrant_calls_{0};
};

class RecordingStockCallbacks : public HciBackendCallbacks {
public:
  void initializationComplete() override { init_done_ = true; }
  void hciEventReceived(const std::vector<uint8_t>& evt) override {
    std::lock_guard<std::mutex> lock(mu_);
    events_.push_back(evt);
    cv_.notify_all();
  }
  void aclDataReceived(const std::vector<uint8_t>& acl) override {
    std::lock_guard<std::mutex> lock(mu_);
    acls_.push_back(acl);
    cv_.notify_all();
  }
  void scoDataReceived(const std::vector<uint8_t>&) override {}
  void isoDataReceived(const std::vector<uint8_t>&) override {}

  bool WaitForEventCount(size_t expected, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return events_.size() >= expected; });
  }

  bool WaitForAclCount(size_t expected, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return acls_.size() >= expected; });
  }

  std::vector<std::vector<uint8_t>> Events() {
    std::lock_guard<std::mutex> lock(mu_);
    return events_;
  }
  std::vector<std::vector<uint8_t>> Acls() {
    std::lock_guard<std::mutex> lock(mu_);
    return acls_;
  }
  void Clear() {
    std::lock_guard<std::mutex> lock(mu_);
    events_.clear();
    acls_.clear();
  }

  bool init_done_ = false;

private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::vector<uint8_t>> events_;
  std::vector<std::vector<uint8_t>> acls_;
};

class HciBackendMuxTest : public ::testing::Test {
protected:
  void SetUp() override {
    fake_ = std::make_shared<FakeHciBackend>();
    stock_cb_ = std::make_shared<RecordingStockCallbacks>();
    mux_ = HciBackendMux::Wrap(fake_, /*register_as_active=*/false);
    mux_->initialize(stock_cb_);
    ASSERT_TRUE(stock_cb_->init_done_);

    // Run Stock controller boot queries (matches BCM4389).
    mux_->sendHciCommand(MakeCmd(0x0C03));  // HCI_Reset
    mux_->sendHciCommand(MakeCmd(0x1009));  // Read_BD_ADDR
    mux_->sendHciCommand(MakeCmd(0x1005));  // Read_Buffer_Size
    mux_->sendHciCommand(MakeCmd(0x2060));  // LE_Read_Buffer_Size_V2
    ASSERT_TRUE(stock_cb_->WaitForEventCount(4));
  }

  void TearDown() override {
    if (watch_fd_ >= 0) {
      close(watch_fd_);
      watch_fd_ = -1;
    }
    if (mux_) {
      mux_->Shutdown();
      mux_.reset();
    }
    EXPECT_EQ(fake_->ReentrantCallCount(), 0);
  }

  void OpenWatch() {
    ASSERT_TRUE(mux_->OpenClientFd(&watch_fd_));
    ASSERT_GE(watch_fd_, 0);
  }

  std::shared_ptr<FakeHciBackend> fake_;
  std::shared_ptr<RecordingStockCallbacks> stock_cb_;
  std::shared_ptr<HciBackendMux> mux_;
  int watch_fd_ = -1;
};

TEST_F(HciBackendMuxTest, PartitionsLeBuffersAndVirtualizesWatchResetAndLegacyLe) {
  auto stock_evts = stock_cb_->Events();
  ASSERT_EQ(stock_evts.size(), 4u);
  ASSERT_EQ(Le16(stock_evts[3], 3), 0x2060);
  EXPECT_EQ(stock_evts[3][8], 10);

  OpenWatch();
  fake_->ClearRecorded();
  stock_cb_->Clear();

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd, MakeCmd(0x0C03)));
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(type, kH4Evt);
  EXPECT_EQ(evt[0], 0x0E);
  EXPECT_EQ(Le16(evt, 3), 0x0C03);
  EXPECT_EQ(evt[5], 0x00);
  EXPECT_TRUE(fake_->SentCmds().empty());

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd, MakeCmd(0x2002)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2002);
  EXPECT_EQ(evt[5], 0x00);
  EXPECT_EQ(Le16(evt, 6), 251);
  EXPECT_EQ(evt[8], 5);
  EXPECT_TRUE(fake_->SentCmds().empty());

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd, MakeCmd(0x2060)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2060);
  EXPECT_EQ(evt[5], 0x00);
  EXPECT_EQ(Le16(evt, 6), 251);
  EXPECT_EQ(evt[8], 5);
  EXPECT_EQ(Le16(evt, 9), 0);
  EXPECT_EQ(evt[11], 0);
  EXPECT_TRUE(fake_->SentCmds().empty());

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd, MakeCmd(0x1009)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x1009);
  EXPECT_EQ(evt[5], 0x00);
  EXPECT_EQ(evt[6], 0x2E);
  EXPECT_TRUE(fake_->SentCmds().empty());

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x200B, {0x01, 0x60, 0x00, 0x60, 0x00, 0x01, 0x00})));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x200B);
  EXPECT_EQ(evt[5], 0x0C);
  EXPECT_TRUE(fake_->SentCmds().empty());
}

TEST_F(HciBackendMuxTest, MultiplexesExtendedScanAndProtectsStockRandomAddressRotation) {
  OpenWatch();
  fake_->ClearRecorded();
  stock_cb_->Clear();

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2041, {0x01, 0x00, 0x01, 0x01, 0x60, 0x00, 0x60, 0x00})));
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2041);
  EXPECT_EQ(evt[5], 0x00);

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2042, {0x01, 0x00, 0x00, 0x00, 0x00, 0x00})));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2042);
  EXPECT_EQ(evt[5], 0x00);

  fake_->InjectEvent(MakeExtAdvReport(0xAA));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x3E);
  EXPECT_EQ(evt[2], 0x0D);
  EXPECT_EQ(evt[7], 0xAA);
  EXPECT_TRUE(stock_cb_->Events().empty());

  fake_->ClearRecorded();
  mux_->sendHciCommand(MakeCmd(0x2005, {0x11, 0x22, 0x33, 0x44, 0x55, 0xC1}));
  ASSERT_TRUE(fake_->WaitForCmdCount(3));
  ASSERT_TRUE(stock_cb_->WaitForEventCount(1));
  auto cmds = fake_->SentCmds();
  ASSERT_EQ(cmds.size(), 3u);
  EXPECT_EQ(Le16(cmds[0], 0), 0x2042);
  EXPECT_EQ(cmds[0][3], 0x00);
  EXPECT_EQ(Le16(cmds[1], 0), 0x2005);
  EXPECT_EQ(Le16(cmds[2], 0), 0x2042);
  EXPECT_EQ(cmds[2][3], 0x01);
  ASSERT_EQ(stock_cb_->Events().size(), 1u);
  EXPECT_EQ(Le16(stock_cb_->Events()[0], 3), 0x2005);
  EXPECT_EQ(stock_cb_->Events()[0][5], 0x00);
  EXPECT_EQ(fake_->ReentrantCallCount(), 0);

  stock_cb_->Clear();
  mux_->sendHciCommand(MakeCmd(0x2042, {0x01, 0x01, 0x00, 0x00, 0x00, 0x00}));
  ASSERT_EQ(stock_cb_->Events().size(), 1u);
  EXPECT_EQ(Le16(stock_cb_->Events()[0], 3), 0x2042);

  stock_cb_->Clear();
  fake_->InjectEvent(MakeExtAdvReport(0xBB));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[7], 0xBB);
  ASSERT_EQ(stock_cb_->Events().size(), 1u);
  EXPECT_EQ(stock_cb_->Events()[0][7], 0xBB);
}

TEST_F(HciBackendMuxTest, AtomicWatchConnectSwapsAddrSuspendsStockAutoConnectAndIsolatesHandles) {
  OpenWatch();

  mux_->sendHciCommand(MakeCmd(0x2005, {0x01, 0x02, 0x03, 0x04, 0x05, 0xC0}));
  mux_->sendHciCommand(MakeCmd(0x2042, {0x01, 0x00, 0x00, 0x00, 0x00, 0x00}));
  std::vector<uint8_t> stock_conn =
          MakeExtCreateConn(0x01, 0x01, 0x00, {0, 0, 0, 0, 0, 0}, 0x01);
  mux_->sendHciCommand(stock_conn);

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2005, {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC2})));
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2005);
  EXPECT_EQ(evt[5], 0x00);

  fake_->ClearRecorded();
  stock_cb_->Clear();

  std::vector<uint8_t> watch_conn =
          MakeExtCreateConn(0x00, 0x01, 0x01, {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02}, 0x01);
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd, watch_conn));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);
  EXPECT_EQ(Le16(evt, 4), 0x2043);
  EXPECT_EQ(evt[2], 0x00);

  ASSERT_TRUE(fake_->WaitForCmdCount(4));
  auto cmds = fake_->SentCmds();
  ASSERT_EQ(cmds.size(), 4u);
  EXPECT_EQ(Le16(cmds[0], 0), 0x200E);
  EXPECT_EQ(Le16(cmds[1], 0), 0x2042);
  EXPECT_EQ(cmds[1][3], 0x00);
  EXPECT_EQ(Le16(cmds[2], 0), 0x2005);
  EXPECT_EQ(cmds[2][8], 0xC2);
  EXPECT_EQ(Le16(cmds[3], 0), 0x2043);
  EXPECT_TRUE(stock_cb_->Events().empty());

  // Incoming Peripheral connection (role == 0x01) during Watch connect -> goes to Stock!
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0010, /*role=*/0x01));
  ASSERT_EQ(stock_cb_->Events().size(), 1u);
  EXPECT_EQ(Le16(stock_cb_->Events()[0], 4), 0x0010);

  fake_->ClearRecorded();
  stock_cb_->Clear();
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0042, /*role=*/0x00));

  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x3E);
  EXPECT_EQ(evt[2], 0x0A);
  EXPECT_EQ(Le16(evt, 4), 0x0042);
  EXPECT_TRUE(stock_cb_->Events().empty());

  ASSERT_TRUE(fake_->WaitForCmdCount(3));
  cmds = fake_->SentCmds();
  ASSERT_EQ(cmds.size(), 3u);
  EXPECT_EQ(Le16(cmds[0], 0), 0x2005);
  EXPECT_EQ(cmds[0][8], 0xC0);
  EXPECT_EQ(Le16(cmds[1], 0), 0x2042);
  EXPECT_EQ(cmds[1][3], 0x01);
  EXPECT_EQ(Le16(cmds[2], 0), 0x2043);

  fake_->InjectAcl(MakeAcl(0x0010, {0x01, 0x02}));
  fake_->InjectAcl(MakeAcl(0x0042, {0xAA, 0xBB}));
  ASSERT_EQ(stock_cb_->Acls().size(), 1u);
  EXPECT_EQ(Le16(stock_cb_->Acls()[0], 0) & 0x0FFF, 0x0010);

  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(type, kH4Acl);
  EXPECT_EQ(Le16(evt, 0) & 0x0FFF, 0x0042);

  stock_cb_->Clear();
  fake_->InjectEvent({0x13, 0x09, 0x02, 0x10, 0x00, 0x02, 0x00, 0x42, 0x00, 0x03, 0x00});
  ASSERT_EQ(stock_cb_->Events().size(), 1u);
  EXPECT_EQ(stock_cb_->Events()[0][0], 0x13);
  EXPECT_EQ(stock_cb_->Events()[0][2], 0x01);
  EXPECT_EQ(Le16(stock_cb_->Events()[0], 3), 0x0010);
  EXPECT_EQ(Le16(stock_cb_->Events()[0], 5), 0x0002);

  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(type, kH4Evt);
  EXPECT_EQ(evt[0], 0x13);
  EXPECT_EQ(evt[2], 0x01);
  EXPECT_EQ(Le16(evt, 3), 0x0042);
  EXPECT_EQ(Le16(evt, 5), 0x0003);

  fake_->ClearRecorded();
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd, MakeCmd(0x0406, {0x10, 0x00, 0x13})));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);
  EXPECT_EQ(evt[2], 0x02);
  EXPECT_TRUE(fake_->SentCmds().empty());

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Acl, MakeAcl(0x0010, {0xDE, 0xAD})));
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Acl, MakeAcl(0x0042, {0xCA, 0xFE})));
  ASSERT_TRUE(fake_->WaitForAclCount(1));
  EXPECT_EQ(Le16(fake_->SentAcls()[0], 0) & 0x0FFF, 0x0042);
}

TEST_F(HciBackendMuxTest, StockCancelsSuspendedAutoConnectDuringWatchConnectCleanly) {
  OpenWatch();

  mux_->sendHciCommand(MakeCmd(0x2005, {0x01, 0x02, 0x03, 0x04, 0x05, 0xC0}));
  mux_->sendHciCommand(MakeExtCreateConn(0x01, 0x01, 0x00, {0, 0, 0, 0, 0, 0}, 0x01));

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 6}, 0x01)));
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);

  // While Watch connect is pending, Stock cancels its suspended auto-connect!
  fake_->ClearRecorded();
  stock_cb_->Clear();
  mux_->sendHciCommand(MakeCmd(0x200E));
  auto stock_evts = stock_cb_->Events();
  ASSERT_EQ(stock_evts.size(), 2u);
  EXPECT_EQ(stock_evts[0][0], 0x0E);
  EXPECT_EQ(Le16(stock_evts[0], 3), 0x200E);
  EXPECT_EQ(stock_evts[0][5], 0x00);
  EXPECT_EQ(stock_evts[1][0], 0x3E);
  EXPECT_EQ(stock_evts[1][2], 0x0A);
  EXPECT_EQ(stock_evts[1][3], 0x02);
  // Real controller was NOT touched!
  EXPECT_TRUE(fake_->SentCmds().empty());

  // Now Watch completes -> Stock auto-connect MUST NOT be re-armed!
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0055, 0x00));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 4), 0x0055);
  // Wait briefly for restore bundle (if any) to drain.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  for (const auto& c : fake_->SentCmds()) {
    EXPECT_NE(Le16(c, 0), 0x2043);
  }
}

TEST_F(HciBackendMuxTest, WatchClientCrashCleansUpHandleAndScanAutomatically) {
  OpenWatch();
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2042, {0x01, 0x00, 0x00, 0x00, 0x00, 0x00})));
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 6}, 0x01)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0077, 0x00));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 4), 0x0077);

  fake_->ClearRecorded();
  stock_cb_->Clear();

  close(watch_fd_);
  watch_fd_ = -1;

  ASSERT_TRUE(fake_->WaitForOpcode(0x0406));
  auto cmds = fake_->SentCmds();
  bool saw_scan_off = false;
  bool saw_disconnect_77 = false;
  for (const auto& c : cmds) {
    if (Le16(c, 0) == 0x2042 && c[3] == 0x00) {
      saw_scan_off = true;
    }
    if (Le16(c, 0) == 0x0406 && (Le16(c, 3) & 0x0FFF) == 0x0077) {
      saw_disconnect_77 = true;
    }
  }
  EXPECT_TRUE(saw_scan_off);
  EXPECT_TRUE(saw_disconnect_77);
  EXPECT_TRUE(stock_cb_->Events().empty());
}

TEST(HciBackendMuxLifecycleTest, PreInitRegistrationGuardAndShutdownTeardownSafety) {
  auto fake = std::make_shared<FakeHciBackend>();
  fake->defer_init_complete_ = true;
  auto stock_cb = std::make_shared<RecordingStockCallbacks>();
  auto mux = HciBackendMux::Wrap(fake, /*register_as_active=*/true);

  int fd = -1;
  // Must NOT register as active before initialize() + OnRealInitComplete().
  EXPECT_FALSE(HciBackendMux::OpenActiveClientFd(&fd));
  EXPECT_EQ(fd, -1);

  mux->initialize(stock_cb);
  EXPECT_FALSE(HciBackendMux::OpenActiveClientFd(&fd));
  EXPECT_FALSE(mux->OpenClientFd(&fd));

  fake->CompleteInit();
  EXPECT_TRUE(stock_cb->init_done_);

  ASSERT_TRUE(HciBackendMux::OpenActiveClientFd(&fd));
  ASSERT_GE(fd, 0);

  // CloseActiveClient revokes active Watch socket cleanly.
  HciBackendMux::CloseActiveClient();
  EXPECT_TRUE(WaitForSocketEof(fd));
  close(fd);
  fd = -1;

  // Can re-open while active, then Shutdown tears down safely and unregisters g_active_mux.
  ASSERT_TRUE(HciBackendMux::OpenActiveClientFd(&fd));
  ASSERT_GE(fd, 0);

  mux->Shutdown();
  EXPECT_TRUE(WaitForSocketEof(fd));
  close(fd);
  fd = -1;

  EXPECT_FALSE(HciBackendMux::OpenActiveClientFd(&fd));
  // Post-Shutdown calls and repeated Shutdown() must be safe no-ops.
  mux->sendHciCommand(MakeCmd(0x1009));
  mux->sendAclData(MakeAcl(0x0010, {0x01}));
  fake->InjectEvent(MakeExtAdvReport(0x11));
  mux->Shutdown();
  EXPECT_EQ(fake->ReentrantCallCount(), 0);
}

TEST_F(HciBackendMuxTest, EnforcesWatchAclCreditsPacketLengthBcFlagAndNoFakeCredits) {
  // Verify uninitialized buffers report 0 credits (NEVER synthesize fake 4 credits).
  auto fresh_fake = std::make_shared<FakeHciBackend>();
  auto fresh_cb = std::make_shared<RecordingStockCallbacks>();
  auto fresh_mux = HciBackendMux::Wrap(fresh_fake, /*register_as_active=*/false);
  fresh_mux->initialize(fresh_cb);
  int fresh_fd = -1;
  ASSERT_TRUE(fresh_mux->OpenClientFd(&fresh_fd));
  ASSERT_TRUE(SendWatchH4(fresh_fd, kH4Cmd, MakeCmd(0x2002)));
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(fresh_fd, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2002);
  EXPECT_EQ(evt[8], 0);  // Must report 0, never fake 4!
  ASSERT_TRUE(SendWatchH4(fresh_fd, kH4Cmd, MakeCmd(0x2060)));
  ASSERT_TRUE(RecvWatchH4(fresh_fd, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2060);
  EXPECT_EQ(evt[8], 0);
  close(fresh_fd);
  fresh_mux->Shutdown();

  // Now test credit enforcement with BCM4389 5-credit Watch reservation on mux_.
  OpenWatch();
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 6}, 0x01)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0042, 0x00));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  ASSERT_EQ(Le16(evt, 4), 0x0042);

  fake_->ClearRecorded();
  // Send 5 valid ACL packets (fills all 5 Watch LE ACL credits).
  for (uint8_t i = 0; i < 5; ++i) {
    ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Acl, MakeAcl(0x0042, {0xA0, i})));
  }
  ASSERT_TRUE(fake_->WaitForAclCount(5));

  // Failed Disconnection_Complete (status != 0x00) must NOT erase handle or credits.
  fake_->InjectEvent({0x05, 0x04, 0x1F, 0x42, 0x00, 0x00});
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x05);
  EXPECT_EQ(evt[2], 0x1F);

  // Malformed Number_Of_Completed_Packets (count = 64 > 63) must be rejected safely.
  std::vector<uint8_t> malformed_nocp(3 + 64 * 4, 0x00);
  malformed_nocp[0] = 0x13;
  malformed_nocp[1] = 0xFF;
  malformed_nocp[2] = 64;
  fake_->InjectEvent(malformed_nocp);

  // Return 2 credits via Number_Of_Completed_Packets -> 2 more packets must succeed.
  fake_->InjectEvent({0x13, 0x05, 0x01, 0x42, 0x00, 0x02, 0x00});
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x13);

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Acl, MakeAcl(0x0042, {0xB0, 0x01})));
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Acl, MakeAcl(0x0042, {0xB0, 0x02})));
  ASSERT_TRUE(fake_->WaitForAclCount(7));

  // 6th in-flight packet exceeds 5-credit limit -> must drop & disconnect Watch cleanly!
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Acl, MakeAcl(0x0042, {0xFF})));
  EXPECT_TRUE(WaitForSocketEof(watch_fd_));
  ASSERT_TRUE(fake_->WaitForOpcode(0x0406));
  EXPECT_EQ(fake_->SentAcls().size(), 7u);
  close(watch_fd_);
  watch_fd_ = -1;

  // Test oversized ACL (> 251 bytes) and non-zero bc_flag rejection.
  OpenWatch();
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 7}, 0x01)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0043, 0x00));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->ClearRecorded();

  std::vector<uint8_t> oversized(252, 0x55);
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Acl, MakeAcl(0x0043, oversized)));
  EXPECT_TRUE(WaitForSocketEof(watch_fd_));
  EXPECT_TRUE(fake_->SentAcls().empty());
  close(watch_fd_);
  watch_fd_ = -1;

  OpenWatch();
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 8}, 0x01)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0044, 0x00));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->ClearRecorded();

  // flags_nibble = 0x06 sets bc_flag = 0b01 (bits 14..15 non-zero).
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Acl, MakeAcl(0x0044, {0x11, 0x22}, /*flags_nibble=*/0x06)));
  EXPECT_TRUE(WaitForSocketEof(watch_fd_));
  EXPECT_TRUE(fake_->SentAcls().empty());
}

TEST_F(HciBackendMuxTest, RejectsInvalidWatchExtCreateConnectionParams) {
  OpenWatch();
  fake_->ClearRecorded();

  uint8_t type = 0;
  std::vector<uint8_t> evt;

  // 1. Filter_Policy = 0x01 (Filter Accept List) -> MUST reject with 0x12!
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x01, 0x01, 0x01, {1, 2, 3, 4, 5, 6}, 0x01)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);
  EXPECT_EQ(Le16(evt, 4), 0x2043);
  EXPECT_EQ(evt[2], 0x12);

  // 2. Own_Address_Type = 0x02 (Resolving List) -> MUST reject with 0x12!
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x02, 0x01, {1, 2, 3, 4, 5, 6}, 0x01)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);
  EXPECT_EQ(Le16(evt, 4), 0x2043);
  EXPECT_EQ(evt[2], 0x12);

  // 3. Initiating_PHYs = 0x00 or reserved bit 0x08 -> MUST reject with 0x12!
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 6}, 0x00)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);
  EXPECT_EQ(evt[2], 0x12);

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2043, {0x00, 0x01, 0x01, 1, 2, 3, 4, 5, 6, 0x08})));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);
  EXPECT_EQ(evt[2], 0x12);

  // 4. Truncated payload (missing 16-byte PHY param block) -> MUST reject with 0x12!
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2043, {0x00, 0x01, 0x01, 1, 2, 3, 4, 5, 6, 0x01})));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);
  EXPECT_EQ(evt[2], 0x12);

  EXPECT_TRUE(fake_->SentCmds().empty());
}

TEST_F(HciBackendMuxTest, CleanupDisconnectFailureReleasesHandleAndDoesNotPoisonStock) {
  OpenWatch();
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 6}, 0x01)));
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0066, 0x00));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  ASSERT_EQ(Le16(evt, 4), 0x0066);

  // Controller rejects Disconnect(0x0066) with CommandStatus=0x02 (Unknown Connection).
  fake_->fail_disconnect_ = true;
  fake_->ClearRecorded();
  stock_cb_->Clear();

  close(watch_fd_);
  watch_fd_ = -1;

  ASSERT_TRUE(fake_->WaitForOpcode(0x0406));
  // Wait briefly for CommandStatus(0x0406, 0x02) handling to complete.
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  // Handle 0x0066 must be immediately freed so Stock reusing 0x0066 receives its ACL & events!
  fake_->InjectAcl(MakeAcl(0x0066, {0xDE, 0xAD}));
  ASSERT_TRUE(stock_cb_->WaitForAclCount(1));
  EXPECT_EQ(Le16(stock_cb_->Acls()[0], 0) & 0x0FFF, 0x0066);

  // Also test defense-in-depth: BR/EDR Connection_Complete (0x03) clears stale handle.
  fake_->InjectEvent({0x03, 0x0B, 0x00, 0x66, 0x00, 1, 2, 3, 4, 5, 6, 0x01, 0x00});
  ASSERT_TRUE(stock_cb_->WaitForEventCount(1));
}

TEST_F(HciBackendMuxTest, SanitizesWatchExtScanEnableProtectsStockScanAndHandlesScanTimeout) {
  OpenWatch();
  fake_->ClearRecorded();
  stock_cb_->Clear();

  // Stock configures scan parameters and enables scanning.
  mux_->sendHciCommand(MakeCmd(0x2041, {0x01, 0x00, 0x01, 0x01, 0x40, 0x00, 0x20, 0x00}));
  mux_->sendHciCommand(MakeCmd(0x2042, {0x01, 0x01, 0x00, 0x00, 0x00, 0x00}));
  ASSERT_TRUE(stock_cb_->WaitForEventCount(2));

  fake_->ClearRecorded();
  uint8_t type = 0;
  std::vector<uint8_t> evt;

  // Watch invalid Scanning_Filter_Policy = 0x01 -> rejected with 0x12.
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2041, {0x01, 0x01, 0x01, 0x01, 0x60, 0x00, 0x60, 0x00})));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2041);
  EXPECT_EQ(evt[5], 0x12);

  // Watch valid 0x2041 while Stock is scanning -> synthesized OK, Stock's scan params untouched!
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2041, {0x01, 0x00, 0x01, 0x00, 0x80, 0x00, 0x10, 0x00})));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2041);
  EXPECT_EQ(evt[5], 0x00);
  EXPECT_TRUE(fake_->SentCmds().empty());

  // Stop Stock scan so Watch's 0x2042 forwards to controller, and pass non-zero Filter_Duplicates /
  // Duration / Period -> mux MUST force all three to 0!
  mux_->sendHciCommand(MakeCmd(0x2042, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
  fake_->ClearRecorded();

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2042, {0x01, 0x01, 0x32, 0x00, 0x10, 0x00})));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(Le16(evt, 3), 0x2042);
  EXPECT_EQ(evt[5], 0x00);

  ASSERT_TRUE(fake_->WaitForCmdCount(1));
  auto cmds = fake_->SentCmds();
  ASSERT_EQ(cmds[0].size(), 9u);
  EXPECT_EQ(Le16(cmds[0], 0), 0x2042);
  EXPECT_EQ(cmds[0][3], 0x01);  // Enable = 1
  EXPECT_EQ(cmds[0][4], 0x00);  // Filter_Duplicates forced to 0
  EXPECT_EQ(Le16(cmds[0], 5), 0x0000);  // Duration forced to 0
  EXPECT_EQ(Le16(cmds[0], 7), 0x0000);  // Period forced to 0

  // LE Scan Timeout (0x3E subevent 0x11) while Stock wants scan -> mux re-enables scan!
  mux_->sendHciCommand(MakeCmd(0x2042, {0x01, 0x00, 0x00, 0x00, 0x00, 0x00}));
  fake_->ClearRecorded();
  fake_->InjectEvent({0x3E, 0x01, 0x11});
  ASSERT_TRUE(fake_->WaitForOpcode(0x2042));
  EXPECT_EQ(fake_->SentCmds()[0][3], 0x01);
}

TEST_F(HciBackendMuxTest, WatchTxQueuePreservesInFlightFrameAndDisconnectsOnControlSaturation) {
  OpenWatch();
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeCmd(0x2042, {0x01, 0x00, 0x00, 0x00, 0x00, 0x00})));
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));

  // Flood > 600 advertising reports while Watch socket is paused, followed by a control event.
  // Eviction must never corrupt an in-flight frame, and control event must arrive cleanly.
  for (int i = 0; i < 650; ++i) {
    fake_->InjectEvent(MakeExtAdvReport(static_cast<uint8_t>(i & 0xFF)));
  }
  // Hardware_Error (0x10) is a non-adv control event delivered to Watch.
  fake_->InjectEvent({0x10, 0x01, 0x5A});

  bool saw_hw_err = false;
  for (int i = 0; i < 700; ++i) {
    ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
    EXPECT_EQ(type, kH4Evt);
    if (evt[0] == 0x10) {
      EXPECT_EQ(evt[2], 0x5A);
      saw_hw_err = true;
      break;
    }
    EXPECT_EQ(evt[0], 0x3E);
    EXPECT_EQ(evt[2], 0x0D);
  }
  EXPECT_TRUE(saw_hw_err);

  // Now establish a Watch handle and saturate watch_tx_queue_ with > 600 non-adv control events
  // without reading from watch_fd_. Mux must disconnect Watch rather than silently dropping.
  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 9}, 0x01)));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0091, 0x00));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  fake_->ClearRecorded();

  // Shrink receive buffer so kernel socket fills rapidly and watch_tx_queue_ backs up.
  int small_buf = 4096;
  (void)setsockopt(watch_fd_, SOL_SOCKET, SO_RCVBUF, &small_buf, sizeof(small_buf));
  std::vector<uint8_t> big_acl = MakeAcl(0x0091, std::vector<uint8_t>(240, 0x77));
  for (int i = 0; i < 2000; ++i) {
    fake_->InjectAcl(big_acl);
  }
  ASSERT_TRUE(fake_->WaitForOpcode(0x0406));
}

TEST_F(HciBackendMuxTest, CapsWatchCmdQueueAndPrioritizesStockCommands) {
  OpenWatch();
  fake_->auto_respond_ = false;
  fake_->ClearRecorded();
  stock_cb_->Clear();

  // 1st Watch command goes in-flight; next 8 fill kMaxWatchQueuedCmds (8); 10th must be rejected!
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd, MakeCmd(0x2003)));
  }
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));
  EXPECT_EQ(evt[0], 0x0F);
  EXPECT_EQ(Le16(evt, 4), 0x2003);
  EXPECT_EQ(evt[2], 0x0C);  // Command Disallowed!

  ASSERT_TRUE(fake_->WaitForCmdCount(1));
  // Queue a Stock command (0x1405) behind the 8 queued Watch commands.
  mux_->sendHciCommand(MakeCmd(0x1405, {0x10, 0x00}));

  // Complete the in-flight Watch command -> Stock command MUST jump ahead of queued Watch cmds!
  fake_->InjectEvent(MakeCmdComplete(0x2003, 0x00, {0xFF, 0, 0, 0, 0, 0, 0, 0}));
  ASSERT_TRUE(fake_->WaitForCmdCount(2));
  EXPECT_EQ(Le16(fake_->SentCmds()[1], 0), 0x1405);
}

TEST_F(HciBackendMuxTest, RestoresDirtyStockRandomAddrAndDisconnectsRacedCancelledStockConn) {
  OpenWatch();

  mux_->sendHciCommand(MakeCmd(0x2005, {0x01, 0x02, 0x03, 0x04, 0x05, 0xC0}));
  mux_->sendHciCommand(MakeExtCreateConn(0x01, 0x01, 0x00, {0, 0, 0, 0, 0, 0}, 0x01));

  // Delay the cancel event so we can exercise races during awaiting_internal_stock_cancel_evt_.
  fake_->auto_cancel_conn_event_ = false;
  fake_->ClearRecorded();
  stock_cb_->Clear();

  ASSERT_TRUE(SendWatchH4(watch_fd_, kH4Cmd,
                          MakeExtCreateConn(0x00, 0x01, 0x01, {1, 2, 3, 4, 5, 6}, 0x01)));
  ASSERT_TRUE(fake_->WaitForOpcode(0x200E));

  // While awaiting_internal_stock_cancel_evt_ is true:
  // 1) Stock rotates its random address (must be marked dirty and restored later!).
  mux_->sendHciCommand(MakeCmd(0x2005, {0x99, 0x88, 0x77, 0x66, 0x55, 0xC9}));
  // 2) Stock cancels its own connect!
  mux_->sendHciCommand(MakeCmd(0x200E));
  ASSERT_EQ(stock_cb_->Events().size(), 3u);  // CC(0x2005), CC(0x200E), synthetic cancel
  stock_cb_->Clear();

  // Controller races: Stock's connect actually succeeded (handle 0x0088) right before 0x200E!
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0088, 0x00));

  // Stock MUST NOT receive handle 0x0088; mux must disconnect 0x0088 internally!
  ASSERT_TRUE(fake_->WaitForOpcode(0x0406));
  EXPECT_TRUE(stock_cb_->Events().empty());

  // Watch connect runs and completes; mux must restore Stock's dirty random addr (0xC9)!
  uint8_t type = 0;
  std::vector<uint8_t> evt;
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));  // CS(0x2043)
  fake_->ClearRecorded();
  fake_->InjectEvent(MakeLeEnhancedConnComplete(0x00, 0x0089, 0x00));
  ASSERT_TRUE(RecvWatchH4(watch_fd_, &type, &evt));  // LE Enhanced Conn Complete(0x0089)
  ASSERT_TRUE(fake_->WaitForOpcode(0x2005));
  auto cmds = fake_->SentCmds();
  bool saw_dirty_addr_restore = false;
  for (const auto& c : cmds) {
    if (Le16(c, 0) == 0x2005 && c.size() >= 9 && c[8] == 0xC9) {
      saw_dirty_addr_restore = true;
    }
  }
  EXPECT_TRUE(saw_dirty_addr_restore);
}

}  // namespace
}  // namespace bluetooth::hal

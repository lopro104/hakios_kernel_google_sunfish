/*
 * From QcomBaseband (https://github.com/UniXNU/QcomBaseband, dd0199c), by HoshinoYumeka, extracted
 * from Trogdor-ipadOS; the bridge between Apple's baseband stack and a Qualcomm modem's QMI over QRTR. Its licence:
 *
 * BSD 2-Clause License
 *
 * Copyright (c) 2026, Trogdor-ipadOS contributors
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * Changes for HakiOS are marked "HakiOS:".
 */
// SPDX-License-Identifier: BSD-2-Clause
// The cellular bridge: the IOKit side of Apple's PCIe baseband (AppleBaseband, AppleBasebandPCIControl and one
// AppleBasebandPCIInterface per channel, with the user-client classes the sandbox knows them by) over this SoC's modem. ABM and
// BBUpdater talk to these as to an MHI modem; the QMUX channels go to the modem's QMI services over QRTR (coachz_bb_qmux.h), the
// sahara channel is answered by a device end that reads and drops the firmware it is offered (coachz_bb_sahara.h), and the board
// methods are answered by coachz_bb_control.h. Started only with /chosen/coachz-baseband (tools/xnu_screen.py --baseband).
//
// Threads: the Wi-Fi thread owns QRTR (bsd/dev/coachz_wifi.c): it hands modem messages to coachz_baseband_qrtr and sends what
// coachz_baseband_poll gives it. User threads only queue. One lock covers the bridge state and the queues; user memory is copied
// outside it, and asynchronous reads complete on a thread call.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>                // HakiOS: PE_parse_boot_argn
#include <sys/sysctl.h>

#include "coachz_bb_ims.h"
#include "coachz_bb_qmux.h"
#include "coachz_bb_sahara.h"
#include "coachz_bb_control.h"
#include "coachz_bb_channels.h"
#include "coachz_bb_data.h"
#include "coachz_bb_pdp.h"
#include "coachz_bb_esim.h"
#include "coachz_bb_uim.h"
#include "coachz_bb_voice.h"

// the DSP's driver (board/sm7150_adsp.c); absent on other boards
extern "C" void hakios_voice_calls(bool sound, uint32_t states) __attribute__((weak));
extern "C" void hakios_voice_mute(bool muted) __attribute__((weak));

#define BB_FRAME_MAX (64u * 1024u)       // one read or write: a QMUX frame, a SAHARA packet or a READ_DATA answer
// Frames waiting for ABM, per channel. At boot the 53 clients' registrations and indications arrive faster than ABM reads; with 64 the
// queue overflowed every boot (5 to 22 frames), a lost VOICE answer made CommCenter reset the baseband (ATCS_TIMEOUT) and lost UIM and
// NAS frames left the SIM and registration state stale until the SIM was reinserted. A dropped frame is a lost answer: keep room.
#define BB_QUEUE 1024u
#define BB_READS 8u                      // asynchronous reads waiting for a frame, per channel
// QMI messages waiting for the Wi-Fi thread. CommCenter asks some 500 things within a second of its start and after each reset. With 64
// the queue overflowed, the lost requests made CommCenter reset the baseband (ATCS_TIMEOUT), which asked them all again: once in,
// a start went round so every 25 s for 12 minutes and more (2026-12-25: 986 lost, 29 resets).
#define BB_TX 1024u
#define BB_TX_BATCH 64u                  // taken at once: more than one flow-controlled service can hold (QRTR_TX_FLOW_HIGH)
#define BB_SYNC_READ_SECONDS 30u

// Which SAHARA images the device end asks for. SBL1 (Qualcomm image id 0x15) is the first image a boot loader requests; the rest of
// a Mav16 boot (rpm, tz, apps, acdb, mba, qdsp6sw in the bbfw) follow once BBUpdater's log shows how it takes this one.
static const uint32_t bb_sahara_images[] = { 0x15 };

namespace {
struct bb_frame { uint32_t len; uint8_t *data; };
struct bb_read { OSAsyncReference64 reference; IOMemoryDescriptor *memory; uint32_t len; void *owner; };
struct bb_channel {
  bb_frame frames[BB_QUEUE];
  uint32_t head, count;
  bb_read reads[BB_READS];
  uint32_t reads_waiting;
  void *owner;
  uint32_t opens, frames_in, frames_out, frames_dropped, bytes_in, bytes_out;
};
struct bb_tx { uint32_t local_port, node, port, len; uint8_t *data; };
}

static IOLock *bb_lock;
static thread_call_t bb_complete_call;
static struct cbq_bridge bb_qmux;
static struct cbs_device bb_sahara;
static struct cbc_state bb_control;
static bb_channel bb_ch[CBH_PUBLISHED];
static bb_tx bb_txq[BB_TX];
static uint32_t bb_tx_head, bb_tx_count, bb_tx_dropped, bb_tx_waits;
// Returns 0 when the transport can't take the message yet (no receive intent at the modem, FIFO full): it is sent again later.
static int (*bb_send)(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length);
static void (*bb_del_client)(uint32_t local_port);
static int bb_published;
// HakiOS: AppleBaseband's interest messages (TelephonyBasebandEventCallback: 0xe3ff8000 + n): reset detected (0) and alive (1)
// as the reset-detect line moves. Queued under bb_lock, sent from a thread call.
#define BB_MSG_RESET_DETECTED 0xe3ff8000u
#define BB_MSG_ALIVE 0xe3ff8001u
static IOService *bb_board;
static thread_call_t bb_note_call;
static uint32_t bb_notes[8], bb_notes_count;
static void bb_note(uint32_t type)
{
  if (bb_notes_count < 8) bb_notes[bb_notes_count++] = type;
  if (bb_note_call) thread_call_enter(bb_note_call);
}
static void bb_notify(thread_call_param_t, thread_call_param_t);
static uint32_t bb_private_seen[64], bb_private_count, bb_ctl_logged;
static uint8_t bb_out[BB_FRAME_MAX];     // answers built under the lock
static uint8_t bb_share[BB_FRAME_MAX];   // a shared client's message with its other transaction (coachz_bb_qmux.h)
static struct cbp_client bb_pdp_clients[CBQ_MAX_CLIENTS];
static uint32_t bb_pdp_owners[CBQ_MAX_CLIENTS];
static struct cbd_setup bb_data;         // the data port setup ModemManager runs for IPA (coachz_bb_data.h)
static int bb_data_slot[2] = { -1, -1 }; // the bridge's own DPM and WDA clients
static uint32_t bb_endpoint_fixes, bb_activations;
static uint8_t bb_fix[2048];
static struct cbe bb_esim;
static int bb_esim_slot = -1;
// HakiOS: boot-arg baseband_pdc=1 (diagnostic, off by default): what carrier/hardware configs (MBN) the modem has
// selected and holds, asked once over PDC (QMI 0x24) by a client of the bridge's own. NAS 0x73 (IMS preference)
// is held or answered DEVICE_NOT_READY; Android's RIL selects/activates configs over PDC, ABM never does.
static int bb_pdc_slot = -1;
static struct cbu bb_uim;                 // HakiOS: the SIM's state, and its activation when nobody else did it (coachz_bb_uim.h)
static int bb_uim_slot = -1;              // the bridge's own UIM client for it, taken when first needed
static uint32_t bb_uim_lines;
static uint32_t bb_pdc_state;   // 0 not asked, 1 asked, 2 off
static uint32_t bb_pdc_said;
static char bb_pdc_lines[40][160];   // kept for the 30 s reports: the probe runs before anyone can read the dmesg ring
static uint32_t bb_pdc_kept, bb_pdc_reports;
static uint32_t bb_pdc_mode;              // baseband_pdc value: 1 ask, 2 also select + activate the DSDS hardware config
static uint8_t bb_pdc_hw_id[4][41];       // listed hardware config IDs: [0] = length
static uint32_t bb_pdc_dsds_done;
static int bb_pdc_dsds_index = -1;        // the DSDS hardware config's list index, once its info came back
extern "C" void loader_log_line(const char *line);
extern "C" void sweet_mpss_request_restart(void);
static void bb_pdc_keep(const char *line)
{
  printf("%s", line);
  loader_log_line(line);   // the loader's log too: readable after a boot that lost its network (a modem restart takes Wi-Fi)
  if (bb_pdc_kept < 40) strlcpy(bb_pdc_lines[bb_pdc_kept++], line, sizeof bb_pdc_lines[0]);
}
static bb_tx bb_uim_held[BB_TX];
static uint32_t bb_uim_head, bb_uim_count;
static uint8_t bb_uim_cid[BB_TX];
static uint8_t *bb_esim_in, *bb_esim_resp;
#define BB_ESIM_BYTES (1024u * 1024u)

static uint32_t bb_now_ms(void)
{
  uint64_t ticks, ns;
  clock_get_uptime(&ticks);
  absolutetime_to_nanoseconds(ticks, &ns);
  return (uint32_t)(ns / 1000000u);
}

extern "C" {
int coachz_baseband_enabled(void);
void coachz_baseband_configure(int (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), void (*del_client)(uint32_t));
void coachz_baseband_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port);
void coachz_baseband_del_server(uint32_t service, uint32_t node, uint32_t port);
int coachz_baseband_qrtr(uint32_t dst_port, uint32_t src_node, uint32_t src_port, const void *body, uint32_t size);
void coachz_baseband_poll(void);
void coachz_baseband_data_poll(void);
void sm7150_mpss_wake(void);
void coachz_baseband_report(unsigned second);
}

// ------------------------------------------------------------------ device tree
__attribute__((unused)) static OSData *bb_chosen(const char *path, const char *key)  // HakiOS: unused
{
  IORegistryEntry *entry = IORegistryEntry::fromPath(path, gIODTPlane);
  if (!entry) return nullptr;
  OSData *value = OSDynamicCast(OSData, entry->getProperty(key));
  if (value) value->retain();
  entry->release();
  return value;
}

// HakiOS: switched on by the boot-arg baseband=1 (off by default), not by /chosen/coachz-baseband.
extern "C" int coachz_baseband_enabled(void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t on = 0;
    PE_parse_boot_argn("baseband", &on, sizeof on);
    cached = on != 0;
  }
  return cached;
}

// HakiOS: the modem's identity for iOS (baseband-chipset mav20, a /baseband node) is in the device tree the loader
// writes with baseband=1 (arch/arm64/boot/src/run.c).

// ------------------------------------------------------------------ queues (bb_lock held)
static void bb_complete(thread_call_param_t, thread_call_param_t);

static void bb_init(void)
{
  if (bb_lock) return;
  bb_lock = IOLockAlloc();
  bb_complete_call = thread_call_allocate(bb_complete, nullptr);
  bb_note_call = thread_call_allocate(bb_notify, nullptr);
  cbq_init(&bb_qmux);
  bb_esim_in = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
  bb_esim_resp = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
  cbe_init(&bb_esim, bb_esim_in, bb_esim_in ? BB_ESIM_BYTES : 0,
           bb_esim_resp, bb_esim_resp ? BB_ESIM_BYTES : 0);
  // Read-only eUICC answers (coachz_bb_esim.h): preserve 16 KiB per entry.
  const uint32_t cache_bytes = CBE_CACHE_ENTRIES * 16384u;
  uint8_t *cache = static_cast<uint8_t *>(IOMallocData(cache_bytes));
  cbe_set_cache(&bb_esim, cache, cache ? cache_bytes : 0);
  cbc_init(&bb_control);
  cbs_init(&bb_sahara, bb_sahara_images, sizeof bb_sahara_images / sizeof bb_sahara_images[0], 0x10000);
}

// Probe: QMI header fields of each message (service, type, message, transaction, length, QMI error), never TLV contents, so no APN,
// ICCID, APDU or address reaches the log. UIM, VINYL and WDS print every message; other services the first 6 of a kind, then each
// power of two. A budget keeps the log ring from filling; the periodic report says how many lines it held back.
#define BB_TRACE_KINDS 512u
#define BB_TRACE_BUDGET 6000u
static uint64_t bb_trace_key[BB_TRACE_KINDS];
static uint32_t bb_trace_count[BB_TRACE_KINDS], bb_trace_lines, bb_trace_held;
// HakiOS: a line per QMI message is a hot path: only with the boot-arg baseband_trace=1.
// HakiOS: when each shared request went to the modem (bb_qmux.txn[i]), and whether its missing answer was said already: the
// 30 s report names those still unanswered after 5 s (with baseband_trace) -- lossless, unlike the dmesg ring.
static uint32_t bb_txn_ms[CBQ_TXNS];
// HakiOS: per shared modem client (so per subscription): requests sent, answered, and still unanswered after 5 s.
// Counted always (cheap), printed only in the 30 s report: does the modem answer the second SIM slot's clients?
static uint32_t bb_sh_sent[CBQ_SHARED], bb_sh_answered[CBQ_SHARED], bb_sh_silent[CBQ_SHARED];
static uint8_t bb_txn_counted[CBQ_TXNS];
// HakiOS: a request the modem leaves unanswered is answered by the bridge, QMI_ERR_INTERNAL, after this long (boot-arg
// baseband_answer_ms, 0: never): CommCenter waits about 10 s, takes silence for a dead modem (ATCS timeout) and has ABM reset it,
// Wi-Fi with it. An error it handles like any the modem gives. As hakios-thyme's umi_bb_pending.h (MIT, the HakiOS authors).
#define BB_ANSWER_MS 8000u
static uint32_t bb_answer_ms = BB_ANSWER_MS, bb_answered_here;
static struct { uint16_t message; uint8_t service, sub; uint32_t count; } bb_here[12];   // which ones, for the 30 s report
static uint8_t bb_txn_said[CBQ_TXNS];
static bool bb_trace_on()
{
  static int on = -1;
  if (on < 0) {
    uint32_t value = 0;
    PE_parse_boot_argn("baseband_trace", &value, sizeof value);
    on = value != 0;
  }
  return on;
}

static void bb_trace(const char *dir, uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)
{
  if (!bb_trace_on()) return;
  if (!service || n < 7u) return;   // CTL has its own SDU layout and its own lines
  const uint32_t type = sdu[0], txn = cbd_rd16(sdu + 1), message = cbd_rd16(sdu + 3);
  const uint32_t error = type == 2u ? (cbd_sdu_ok(sdu, n) ? cbd_error(sdu, n) : 0xfffeu) : 0u;
  const uint64_t key = 1u + ((uint64_t)((uint32_t)dir[0] << 8 | (uint32_t)dir[4]) << 48 |(uint64_t)service << 40 | (uint64_t)type << 32 |
    (uint64_t)message << 16 | error);
  uint32_t count = 0;
  for (uint32_t i = 0, at = (uint32_t)(key * 0x9e3779b97f4a7c15ull >> 55) % BB_TRACE_KINDS; i < BB_TRACE_KINDS; i++, at = (at + 1) % BB_TRACE_KINDS) {
    if (bb_trace_key[at] != key && bb_trace_key[at]) continue;
    bb_trace_key[at] = key;
    count = ++bb_trace_count[at];
    break;
  }
  const bool always = service == CBE_SVC_UIM || service == CBE_SVC_VINYL || service == CBD_SVC_WDS;
  if (!always && count > 6u && (count & (count - 1u))) return;
  if (bb_trace_lines >= BB_TRACE_BUDGET) { bb_trace_held++; return; }
  bb_trace_lines++;
  printf("COACHZ qmi: %s ch %u svc 0x%x cid %u type %u msg 0x%x txn %u len %u err 0x%x n %u t %u\n",
         dir, channel, service, cid, type, message, txn, n, error, count, bb_now_ms());
}
// A QMUX frame (I/F type 1, length, flags, service, client id, then the SDU).
static void bb_trace_frame(const char *dir, uint32_t channel, const uint8_t *frame, uint32_t len)
{
  if (len >= CBQ_HDR + 7u && frame[0] == 1u) bb_trace(dir, channel, frame[4], frame[5], frame + CBQ_HDR, len - CBQ_HDR);
}

// HakiOS: CommCenter asserts on a QMI message whose length field disagrees with its size (QMIServiceMsg: "buf_length ==
// 4 + fMsgLength", a SIGTRAP of the whole process). Each frame for ABM is checked: QMUX length = frame - 1, and the SDU's
// message length = what follows it. A mismatch is named once per service and message (an error path, not per frame).
static void bb_check_frame(uint32_t channel, const uint8_t *f, uint32_t len)
{
  if (len < CBQ_HDR + 2u || f[0] != 1u) return;
  const uint32_t qmux = (uint32_t)(f[1] | f[2] << 8), service = f[4];
  const uint32_t sdu_hdr = service ? 3u : 2u;   // flags, transaction (2 for a service, 1 for CTL)
  uint32_t message = 0, msg_len = 0;
  bool ok = qmux + 1u == len && len >= CBQ_HDR + sdu_hdr + 4u;
  if (ok) {
    const uint8_t *m = f + CBQ_HDR + sdu_hdr;
    message = (uint32_t)(m[0] | m[1] << 8);
    msg_len = (uint32_t)(m[2] | m[3] << 8);
    ok = CBQ_HDR + sdu_hdr + 4u + msg_len == len;
  }
  if (ok) return;
  static uint32_t seen[32], count;
  const uint32_t key = service << 16 | (message & 0xffffu);
  for (uint32_t i = 0; i < count; i++)
    if (seen[i] == key) return;
  if (count < 32) seen[count++] = key;
  printf("COACHZ baseband: malformed QMI frame for ABM on channel %u: %u bytes, QMUX length %u, svc 0x%x msg 0x%x length %u\n", channel, len,
         qmux, service, message, msg_len);
}

static void bb_push(uint32_t channel, const uint8_t *data, uint32_t len)
{
  if (channel == CBH_QMUX1 || channel == CBH_QMUX2) {
    bb_trace_frame("to-host", channel == CBH_QMUX1 ? 1u : 2u, data, len);
    bb_check_frame(channel, data, len);
  }
  bb_channel *c = &bb_ch[channel];
  uint8_t *copy = len && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
  if (!copy || c->count == BB_QUEUE) {
    if (copy) IOFreeData(copy, len);
    // Probe: which answer was lost (header fields only).
    if (c->frames_dropped < 32u)
      printf("COACHZ baseband: dropped frame for ABM on channel %u (%s, %u queued, %u bytes) svc 0x%x type %u msg 0x%x\n", channel,
             copy ? "queue full" : "no memory", c->count, len, len > 4 ? data[4] : 0u, len > CBQ_HDR ? data[CBQ_HDR] : 0u,
             len > CBQ_HDR + 4 ? (uint32_t)(data[CBQ_HDR + 3] | data[CBQ_HDR + 4] << 8) : 0u);
    c->frames_dropped++;
    return;
  }
  memcpy(copy, data, len);
  c->frames[(c->head + c->count++) % BB_QUEUE] = { len, copy };
  c->frames_out++;
  c->bytes_out += len;
  IOLockWakeup(bb_lock, c, false);
  if (c->reads_waiting && bb_complete_call) thread_call_enter(bb_complete_call);
}

static bb_frame bb_pop(uint32_t channel)
{
  bb_channel *c = &bb_ch[channel];
  bb_frame f = { 0, nullptr };
  if (!c->count) return f;
  f = c->frames[c->head];
  c->head = (c->head + 1) % BB_QUEUE;
  c->count--;
  return f;
}

static void bb_flush(uint32_t channel)
{
  for (bb_frame f = bb_pop(channel); f.data; f = bb_pop(channel)) IOFreeData(f.data, f.len);
}

// A QMI message for the modem, sent by the Wi-Fi thread from coachz_baseband_poll.
static void bb_queue_tx(uint32_t local_port, uint32_t node, uint32_t port, const uint8_t *data, uint32_t len)
{
  uint8_t *copy = len ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
  if (!copy || bb_tx_count == BB_TX) {
    if (copy) IOFreeData(copy, len);
    if (bb_tx_dropped++ < 8u) printf("COACHZ baseband: a request for the modem is lost (%s, %u waiting)\n", copy ? "queue full" : "no memory", bb_tx_count);
    return;
  }
  memcpy(copy, data, len);
  bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = { local_port, node, port, len, copy };
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  if (slot < CBQ_MAX_CLIENTS && bb_qmux.client[slot].used && bb_qmux.client[slot].channel == CBQ_INTERNAL)
    bb_trace("int-tx", 0, bb_qmux.client[slot].service, bb_qmux.client[slot].cid, data, len);
}

// BBUEUR13Loader pushes the SBL with SendImage on pbl, frees that transport, opens sahara and waits 40 s for the loaded SBL's HELLO there. So the
// HELLO goes out when sahara opens after a SendImage.
static bool bb_boot_image_sent;

static void bb_sahara_restart(void)
{
  struct cbs_out o;
  bb_flush(CBH_SAHARA);
  cbs_init(&bb_sahara, bb_sahara_images, sizeof bb_sahara_images / sizeof bb_sahara_images[0], 0x10000);
  cbs_start(&bb_sahara, &o);
  for (uint32_t i = 0; i < o.count; i++) bb_push(CBH_SAHARA, o.data[i], o.len[i]);
  printf("COACHZ baseband: sahara hello\n");
}

static void bb_private_note(uint32_t service, uint32_t message)
{
  const uint32_t key = service << 16 | (message & 0xffff);
  for (uint32_t i = 0; i < bb_private_count; i++)
    if (bb_private_seen[i] == key) return;
  if (bb_private_count < 64) bb_private_seen[bb_private_count++] = key;
  printf("COACHZ baseband: private QMI service 0x%x message 0x%x answered not supported\n", service, message);
}

// ------------------------------------------------------------------ PDC probe (bb_lock held; baseband_pdc=1)
static uint32_t bb_pdc_tlv(uint8_t *p, uint8_t type, const void *v, uint16_t len)
{
  p[0] = type; p[1] = (uint8_t)len; p[2] = (uint8_t)(len >> 8);
  memcpy(p + 3, v, len);
  return 3u + len;
}

static void bb_pdc_send(uint16_t txn, uint16_t message, const uint8_t *tlvs, uint32_t tlv_len, const struct cbq_server *server)
{
  uint8_t sdu[64];
  sdu[0] = 0; sdu[1] = (uint8_t)txn; sdu[2] = (uint8_t)(txn >> 8);
  sdu[3] = (uint8_t)message; sdu[4] = (uint8_t)(message >> 8);
  sdu[5] = (uint8_t)tlv_len; sdu[6] = (uint8_t)(tlv_len >> 8);
  memcpy(sdu + 7, tlvs, tlv_len);
  bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_pdc_slot, server->node, server->port, sdu, 7u + tlv_len);
}

static void bb_pdc_select(void)
{
  if (bb_pdc_dsds_index < 0 || bb_pdc_dsds_done || bb_tx_count > BB_TX / 2) return;
  const struct cbq_server *server = cbq_server_find(&bb_qmux, 0x24);
  if (!server) return;
  bb_pdc_dsds_done = 1;
  uint8_t t[64];
  const uint32_t id_len = bb_pdc_hw_id[bb_pdc_dsds_index][0], type = 0, tok = 0x300;
  t[0] = 0x01; t[1] = (uint8_t)(5 + id_len); t[2] = 0;
  memcpy(t + 3, &type, 4); t[7] = (uint8_t)id_len; memcpy(t + 8, &bb_pdc_hw_id[bb_pdc_dsds_index][1], id_len);
  uint32_t n = 8 + id_len;
  n += bb_pdc_tlv(t + n, 0x10, &tok, 4);
  bb_pdc_send(0x60, 0x23, t, n, server);                                                   // Set Selected Config
  bb_pdc_keep("COACHZ pdc: selecting the DSDS hardware config\n");
}

static void bb_pdc_step(void)
{
  if (bb_pdc_state == 1 && bb_pdc_mode >= 2) bb_pdc_select();
  if (bb_pdc_state) return;
  uint32_t on = 0;
  if (!PE_parse_boot_argn("baseband_pdc", &on, sizeof on) || !on) { bb_pdc_state = 2; return; }
  bb_pdc_mode = on;
  const struct cbq_server *server = cbq_server_find(&bb_qmux, 0x24);
  if (bb_data.step != CBD_DONE) return;
  if (!server) {
    static uint32_t first;
    if (!first) first = bb_now_ms();
    if (bb_now_ms() - first > 30000u) {
      uint32_t count = 0;
      for (unsigned i = 0; i < CBQ_MAX_SERVERS; i++) if (bb_qmux.server[i].present) count++;
      char line[160];
      snprintf(line, sizeof line, "COACHZ pdc: the modem lists no PDC service (0x24) after 30 s (%u services); not asked\n", count);
      bb_pdc_keep(line);
      bb_pdc_state = 2;
    }
    return;
  }
  if (bb_pdc_slot < 0) bb_pdc_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, 0x24);
  if (bb_pdc_slot < 0) { bb_pdc_state = 2; return; }
  bb_pdc_state = 1;
  uint8_t t[32];
  uint32_t n;
  const uint8_t one = 1;
  bb_pdc_send(1, 0x20, t, bb_pdc_tlv(t, 0x10, &one, 1), server);                          // Register (indications)
  for (uint32_t type = 0; type < 2; type++) {                                              // 0 hardware, 1 software
    const uint32_t token = 0x100 + type;
    n = bb_pdc_tlv(t, 0x01, &type, 4);
    n += bb_pdc_tlv(t + n, 0x10, &token, 4);
    bb_pdc_send((uint16_t)(2 + type), 0x22, t, n, server);                                 // Get Selected Config
    const uint32_t token2 = 0x200 + type;
    n = bb_pdc_tlv(t, 0x10, &token2, 4);
    n += bb_pdc_tlv(t + n, 0x11, &type, 4);
    bb_pdc_send((uint16_t)(4 + type), 0x24, t, n, server);                                 // List Configs
  }
  bb_pdc_keep("COACHZ pdc: asked (register, selected and listed configs, hardware and software)\n");
}

static bool bb_pdc_has_dsds(const char *d)
{
  for (; d[0] && d[1] && d[2] && d[3]; d++)
    if (d[0] == 'D' && d[1] == 'S' && d[2] == 'D' && d[3] == 'S') return true;
  return false;
}

// Each listed config's description and version (Get Config Info 0x28), the token naming its list index.
static void bb_pdc_info_all(const uint8_t *sdu, uint32_t size)
{
  uint32_t len = 0;
  const uint8_t *v = cbd_find(sdu, size, 0x11, &len);
  const struct cbq_server *server = cbq_server_find(&bb_qmux, 0x24);
  if (!v || !len || !server) return;
  const uint32_t count = v[0];
  uint32_t at = 1;
  for (uint32_t i = 0; i < count && at + 5 <= len; i++) {
    const uint32_t id_len = v[at + 4];
    if (at + 5 + id_len > len || id_len > 40) return;
    uint8_t t[64];
    t[0] = 0x01; t[1] = (uint8_t)(5 + id_len); t[2] = 0;
    memcpy(t + 3, v + at, 5 + id_len);
    uint32_t n = 3 + 5 + id_len;
    const uint32_t token = (cbd_rd32(v + at) << 8) | i;
    if (!cbd_rd32(v + at) && i < 4) { bb_pdc_hw_id[i][0] = (uint8_t)id_len; memcpy(&bb_pdc_hw_id[i][1], v + at + 5, id_len); }
    n += bb_pdc_tlv(t + n, 0x10, &token, 4);
    bb_pdc_send((uint16_t)(0x40 + i), 0x28, t, n, server);
    at += 5 + id_len;
  }
}

static void bb_pdc_answer(const uint8_t *sdu, uint32_t size)
{
  if (size < 7) return;
  const uint32_t message = (uint32_t)(sdu[3] | sdu[4] << 8);
  if (sdu[0] == 4 && message == 0x24) bb_pdc_info_all(sdu, size);
  if (sdu[0] == 4 && message == 0x28) {
    uint32_t len = 0, tlen = 0, slen = 0, vlen = 0;
    const uint8_t *d = cbd_find(sdu, size, 0x12, &len);
    const uint8_t *tok = cbd_find(sdu, size, 0x10, &tlen);
    const uint8_t *sz = cbd_find(sdu, size, 0x11, &slen);
    const uint8_t *ver = cbd_find(sdu, size, 0x13, &vlen);
    char desc[100] = "";
    if (d && len) {
      uint32_t dl = d[0] < len - 1 ? d[0] : len - 1;
      if (dl > sizeof desc - 1) dl = sizeof desc - 1;
      for (uint32_t i = 0; i < dl; i++) desc[i] = d[1 + i] >= 32 && d[1 + i] < 127 ? (char)d[1 + i] : '.';
      desc[dl] = 0;
    }
    char line[160];
    const uint32_t token = tok && tlen == 4 ? cbd_rd32(tok) : 0xffffffffu;
    snprintf(line, sizeof line, "COACHZ pdc: %s config %u: \"%s\" version 0x%x size %u\n", (token >> 8) ? "software" : "hardware",
             token & 0xff, desc, ver && vlen == 4 ? cbd_rd32(ver) : 0, sz && slen == 4 ? cbd_rd32(sz) : 0);
    bb_pdc_keep(line);
    // iOS binds clients to both subscriptions (a dual-SIM iPhone); with no hardware config the modem is single-SIM and
    // never answers the second one's requests (ABM then resets it). The 4a has a DSDS config for pSIM + eSIM: use it.
    const uint32_t index = token & 0xff;
    if (bb_pdc_mode >= 2 && !(token >> 8) && index < 4 && bb_pdc_hw_id[index][0] && bb_pdc_has_dsds(desc))
      bb_pdc_dsds_index = (int)index;   // sent from bb_pdc_step once the send queue has room (27 info requests just filled it)
    return;
  }
  if (sdu[0] == 4 && message == 0x23 && bb_pdc_mode >= 2) {
    uint32_t len = 0;
    const uint8_t *res = cbd_find(sdu, size, 0x01, &len);
    const uint32_t error = res && len >= 2 ? cbd_rd16(res) : 0xffff;
    char line[160];
    snprintf(line, sizeof line, "COACHZ pdc: DSDS hardware config selected: error 0x%x%s\n", error,
             error ? "" : bb_pdc_mode == 4 ? "; nothing more (saved EFS test)" :
             bb_pdc_mode == 3 ? "; restarting the modem (no activation)" : "; activating");
    bb_pdc_keep(line);
    const struct cbq_server *server = cbq_server_find(&bb_qmux, 0x24);
    // baseband_pdc=3: no Activate (whose self-crash the modem doesn't come back from); the AP restarts it instead
    if (!error && bb_pdc_mode == 3) {
      sweet_mpss_request_restart();
      return;
    }
    // baseband_pdc=4: selected only; kern.sweet_rmtfs_save=1 then keeps the EFS for a cold boot with rmtfs_saved=1
    if (bb_pdc_mode == 4) {
      return;
    }
    if (!error && server) {
      uint8_t t[32];
      const uint32_t type = 0, tok = 0x301;
      uint32_t n = bb_pdc_tlv(t, 0x01, &type, 4);
      n += bb_pdc_tlv(t + n, 0x10, &tok, 4);
      bb_pdc_send(0x61, 0x27, t, n, server);                                               // Activate Config
    }
    return;
  }
  if (sdu[0] == 4 && message == 0x27) {
    uint32_t len = 0;
    const uint8_t *res = cbd_find(sdu, size, 0x01, &len);
    char line[160];
    snprintf(line, sizeof line, "COACHZ pdc: DSDS hardware config activated: error 0x%x\n", res && len >= 2 ? cbd_rd16(res) : 0xffff);
    bb_pdc_keep(line);
    return;
  }
  if (message == 0x28 || bb_pdc_said++ >= 24) return;
  char hex[3 * 40 + 1] = "";
  for (uint32_t i = 7, o = 0; i < size && i < 47u; i++, o += 3) snprintf(hex + o, sizeof hex - o, "%02x ", sdu[i]);
  char line[160];
  snprintf(line, sizeof line, "COACHZ pdc: %s 0x%x txn %u (%u bytes): %s\n", sdu[0] == 4 ? "indication" : sdu[0] == 2 ? "response" : "message",
           (uint32_t)(sdu[3] | sdu[4] << 8), (uint32_t)(sdu[1] | sdu[2] << 8), size, hex);
  bb_pdc_keep(line);
}

// ------------------------------------------------------------------ data port setup (bb_lock held)
static void bb_data_step(void)
{
  uint8_t sdu[128];
  uint32_t service = 0;
  const uint32_t n = cbd_next(&bb_data, sdu, sizeof sdu, &service);
  if (!n) {
    printf("COACHZ baseband: data port: DPM open %s 0x%x; WDA set data format error 0x%x, link %d, uplink %d, downlink %d (asked %u), %d datagrams, %d bytes\n",
           bb_data.has_dpm ? "error" : "skipped, no service,", bb_data.dpm_error, bb_data.wda_error, (int)bb_data.llp, (int)bb_data.ul_dap,
           (int)bb_data.dl_dap, cbd_daps[bb_data.dap_index], (int)bb_data.dl_datagrams, (int)bb_data.dl_size);
    return;
  }
  int *slot = &bb_data_slot[service == CBD_SVC_DPM ? 0 : 1];
  if (*slot < 0) *slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, service);
  const struct cbq_server *server = cbq_server_find(&bb_qmux, service);
  if (*slot < 0 || !server) {
    printf("COACHZ baseband: data port: no client for service %u\n", service);
    bb_data.step = CBD_DONE;
    return;
  }
  bb_queue_tx(CBQ_PORT_BASE + (uint32_t)*slot, server->node, server->port, sdu, n);
}

static void bb_data_start(void)
{
  if (bb_data.step != CBD_IDLE) return;
  bb_data.has_dpm = cbq_server_find(&bb_qmux, CBD_SVC_DPM) != nullptr;
  bb_data.has_wda = cbq_server_find(&bb_qmux, CBD_SVC_WDA) != nullptr;
  bb_data_step();
}

// WDS is still entirely owned by CommCenter. Observe only wire lifecycle facts, never credentials or addresses.
static void bb_pdp_note(uint32_t local_port, uint32_t cid, uint32_t channel, const uint8_t *sdu, uint32_t n)
{
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  if (slot >= CBQ_MAX_CLIENTS || !cbd_sdu_ok(sdu, n)) return;
  const uint32_t owner = 1u + cid + (channel << 8);
  if (bb_pdp_owners[slot] != owner) {
    bzero(&bb_pdp_clients[slot], sizeof bb_pdp_clients[slot]);
    bb_pdp_clients[slot].family = 4; // WDS default family, overridden by Set IP Family or Start Network
    bb_pdp_owners[slot] = owner;
  }
  cbp_client &c = bb_pdp_clients[slot];
  if (cbp_observe(&c, sdu, n))
    printf("COACHZ pdp: WDS type %u message 0x%x txn %u mux %u family %u active %u error %u address-fields %u\n",
      sdu[0], cbd_rd16(sdu + 3), cbd_rd16(sdu + 1), c.mux, c.family, c.active,
      sdu[0] == 2 ? cbd_error(sdu, n) : 0, c.settings);
  if (sdu[0] == 0 && cbd_rd16(sdu + 3) == CBP_START) {   // which fields iOS sends, never what is in them (the APN, a login)
    char fields[160] = "";
    uint32_t o = 0;
    for (uint32_t at = 7u, end = 7u + cbd_rd16(sdu + 5); at < end && o + 10u < sizeof fields; at += 3u + cbd_rd16(sdu + at + 1))
      o += (uint32_t)snprintf(fields + o, sizeof fields - o, " %02x:%u", sdu[at], cbd_rd16(sdu + at + 1));
    printf("COACHZ pdp: start asked, fields (type:length)%s\n", fields);
  }
  const bool start_failed = sdu[0] == 2 && cbd_rd16(sdu + 3) == CBP_START && cbd_error(sdu, n);
  if (start_failed || (sdu[0] == 4 && cbd_rd16(sdu + 3) == CBP_STATUS && !c.active)) {
    // libqmi WDS 0x20 responses and 0x22 indications use the same call-end TLVs.
    uint32_t reason_size = 0, verbose_size = 0;
    const uint8_t *reason = cbd_find(sdu, n, 0x10, &reason_size);
    const uint8_t *verbose = cbd_find(sdu, n, 0x11, &verbose_size);
    printf("COACHZ pdp: %s cid %u channel %u mux %u family %u reason-present %u reason %u verbose-present %u type %u code %d\n",
      start_failed ? "start failed" : "disconnected", cid, channel, c.mux, c.family, reason && reason_size == 2u,
      reason && reason_size == 2u ? cbd_rd16(reason) : 0u, verbose && verbose_size == 4u,
      verbose && verbose_size == 4u ? cbd_rd16(verbose) : 0u,
      verbose && verbose_size == 4u ? static_cast<int16_t>(cbd_rd16(verbose + 2)) : 0);
  }
}

static void bb_sim_request(const struct cbq_result &r, const uint8_t *sdu);

// kern.baseband_start, tests of iOS's START_NETWORK on this modem: 1 leave out 0x3e (the APN types), 2 the call type 0x35,
// 4 name the IP family (0x19, as the client set it), 8 leave out the profile 0x31 (the modem's default one is used then)
static int bb_start_try;
SYSCTL_INT(_kern, OID_AUTO, baseband_start, CTLFLAG_RW | CTLFLAG_LOCKED, &bb_start_try, 0, "fields of the data session request");

// kern.baseband_services: the QMI services the modem has, how many clients iOS holds of each, and those it was refused. Numbers only.
static int sysctl_baseband_services(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  enum { room = 1536 };
  char *text = static_cast<char *>(IOMalloc(room));
  size_t n = 0;
  if (!text) return ENOMEM;
  text[0] = 0;
  auto add = [&](const char *format, uint32_t a, uint32_t b) {   // what does not fit is left out, whole
    char one[64];
    const size_t len = (size_t)snprintf(one, sizeof one, format, a, b);
    if (len >= sizeof one || n + len >= room) return;
    memcpy(text + n, one, len + 1);
    n += len;
  };
  if (bb_lock) {
    IOLockLock(bb_lock);
    add("modem (service:clients)", 0, 0);
    for (uint32_t service = 1; service < 0x400u; service++) {
      if (!cbq_server_find(&bb_qmux, service)) continue;
      uint32_t clients = 0;
      for (uint32_t i = 0; i < CBQ_MAX_CLIENTS; i++) clients += bb_qmux.client[i].used && bb_qmux.client[i].service == service;
      add(clients ? " %x:%u" : " %x", service, clients);
    }
    add("; refused (service:times)", 0, 0);
    for (uint32_t service = 1; service < 256u; service++)
      if (bb_qmux.refused[service]) add(" %x:%u", service, bb_qmux.refused[service]);
    add("; Apple's own, not supported (service.message)", 0, 0);
    for (uint32_t i = 0; i < bb_private_count; i++) add(" %x.%x", bb_private_seen[i] >> 16, bb_private_seen[i] & 0xffffu);
    IOLockUnlock(bb_lock);
  }
  const int error = SYSCTL_OUT(req, text, strlen(text) + 1);
  IOFree(text, room);
  return error;
}
// ------------------------------------------------------------------ calls over 4G (ims=1; coachz_bb_ims.h; bb_lock held)
static struct cbi bb_ims;
static int bb_ims_slot[3] = { -1, -1, -1 };   // our clients of WDS, IMSS and IMSA
static uint32_t bb_ims_on = 2;                // 0 off, 1 on, 2: the boot argument is not read yet
static const uint32_t bb_ims_service[3] = { CBD_SVC_WDS, CBI_SVC_IMSS, CBI_SVC_IMSA };

extern "C" int coachz_baseband_ims(void)
{
  if (bb_ims_on == 2) {
    /* ims=1: calls over 4G (VoLTE): the modem's IMS is given the data connection it asks for (off by default while it is new) */
    uint32_t on = 0;
    PE_parse_boot_argn("ims", &on, sizeof on);
    cbi_init(&bb_ims);
    bb_ims_on = on != 0 && coachz_baseband_enabled();
  }
  return bb_ims_on == 1;
}

// The modem or its WDS is gone: everything starts over with the next one.
static void bb_ims_reset(void)
{
  if (!coachz_baseband_ims()) return;
  cbi_init(&bb_ims);
}

static void bb_ims_step(void)
{
  static uint32_t told_state, told_registered = 0xff;
  if (!coachz_baseband_ims()) return;
  if (bb_ims.wanted && cbq_server_find(&bb_qmux, CBD_SVC_WDS)) bb_data_start();
  cbi_step(&bb_ims, bb_data.step == CBD_DONE && cbq_server_find(&bb_qmux, CBD_SVC_WDS), cbq_server_find(&bb_qmux, CBI_SVC_IMSA) != nullptr,
           cbq_server_find(&bb_qmux, CBI_SVC_IMSS) != nullptr, bb_now_ms());
  static struct cbi_msg m;
  while (bb_tx_count < BB_TX && cbi_next(&bb_ims, &m)) {
    if (m.service == CBI_SVC_DCM || m.service == CBI_SVC_RTP) {
      bb_queue_tx(m.service == CBI_SVC_DCM ? CBI_PORT_DCM : CBI_PORT_RTP, m.node, m.port, m.sdu, m.n);
      continue;
    }
    for (uint32_t i = 0; i < 3; i++) {
      if (bb_ims_service[i] != m.service) continue;
      const struct cbq_server *server = cbq_server_find(&bb_qmux, m.service);
      const struct cbq_client *mine = bb_ims_slot[i] < 0 ? nullptr : &bb_qmux.client[bb_ims_slot[i]];
      if (!mine || !mine->used || mine->channel != CBQ_INTERNAL || mine->service != m.service)
        bb_ims_slot[i] = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, m.service);
      if (server && bb_ims_slot[i] >= 0) bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_ims_slot[i], server->node, server->port, m.sdu, m.n);
    }
  }
  if ((bb_ims.state == CBI_UP) != told_state || bb_ims.registered != told_registered) {   // (a few a boot)
    told_state = bb_ims.state == CBI_UP;
    told_registered = bb_ims.registered;
    printf("COACHZ ims: connection %s, registration %u (2: registered), error %u\n", told_state ? "up" : "down", told_registered, bb_ims.reg_error);
  }
}

// kern.hakios.ims: where VoLTE is. No addresses and no numbers.
static int sysctl_ims(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  static const char *const state[] = { "none", "binding", "binding the SIM", "setting IPv6 or IPv4", "looking for the profile", "starting",
    "asking its address", "claiming the address", "telling the modem", "up" };
  static const char *const registration[] = { "no", "registering", "YES", "limited" };
  char line[500];
  if (!bb_lock || !coachz_baseband_ims()) {
    snprintf(line, sizeof line, "off");
  } else {
    IOLockLock(bb_lock);
    const struct cbi *c = &bb_ims;
    snprintf(line, sizeof line, "asked for %u times%s; connection: %s%s, up %u times, refused %u (error %u), ended by reason %u; %u packets sent; "
             "registered: %s (error %u); calls over 4G: %s, messages: %s; setting %s (error %u); lost %u", c->asks, c->wanted ? ", wanted" : "", state[c->state],
             c->ipv4 ? " (IPv4)" : "", c->ups, c->refused, c->start_error, c->end_reason, c->sent, c->registered < 4 ? registration[c->registered] : "not told",
             c->reg_error, c->voice == 2 ? "YES" : c->voice == 1 ? "limited" : c->voice == 0 ? "no" : "not told",
             c->sms == 2 ? "yes" : c->sms == 1 ? "limited" : c->sms == 0 ? "no" : "not told",
             c->set_error == 0 ? "taken" : c->set_error == 0xffff ? "not answered" : "refused", c->set_error == 0xffff ? 0u : c->set_error, c->lost);
    IOLockUnlock(bb_lock);
  }
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}
SYSCTL_DECL(_kern_hakios);
// kern.hakios.ims_on=1 (root): as ims=1, from now on. Never off again before a restart: the modem holds on to it.
static int sysctl_ims_on(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int on = coachz_baseband_ims();
  const int error = sysctl_handle_int(oidp, &on, 0, req);
  if (error || !req->newptr) return error;
  if (on != 1 || !coachz_baseband_enabled()) return EINVAL;
  __atomic_store_n(&bb_ims_on, 1u, __ATOMIC_RELEASE);
  sm7150_mpss_wake();
  return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, ims_on, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, sysctl_ims_on, "I", "calls over 4G: 1 starts them");
SYSCTL_PROC(_kern_hakios, OID_AUTO, ims, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, sysctl_ims, "A", "calls over 4G: the connection and the registration");
SYSCTL_PROC(_kern, OID_AUTO, baseband_services, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, sysctl_baseband_services, "A", "the modem's QMI services and iOS's use of them");
static uint8_t bb_start_sdu[512];
static uint32_t bb_start_fix(const struct cbq_result &r, const uint8_t *sdu)
{
  if (!bb_start_try || r.service != CBD_SVC_WDS || sdu[0] != 0 || r.len + 4u > sizeof bb_start_sdu || !cbd_sdu_ok(sdu, r.len) ||
      cbd_rd16(sdu + 3) != CBP_START) return 0;
  uint32_t w = 7;
  memcpy(bb_start_sdu, sdu, 7);
  if (bb_start_try & 4) {
    const uint32_t slot = r.local_port - CBQ_PORT_BASE;
    const uint8_t family = slot < CBQ_MAX_CLIENTS && bb_pdp_clients[slot].family == 6 ? 6 : 4;
    w += cbd_tlv(bb_start_sdu + w, sizeof bb_start_sdu - w, 0x19, &family, 1);
  }
  for (uint32_t at = 7u, end = 7u + cbd_rd16(sdu + 5); at < end; at += 3u + cbd_rd16(sdu + at + 1)) {
    const uint8_t t = sdu[at];
    if ((t == 0x3e && (bb_start_try & 1)) || (t == 0x35 && (bb_start_try & 2)) || (t == 0x19 && (bb_start_try & 4)) ||
        (t == 0x31 && (bb_start_try & 8))) continue;
    w += cbd_tlv(bb_start_sdu + w, sizeof bb_start_sdu - w, t, sdu + at + 3, cbd_rd16(sdu + at + 1));
  }
  cbd_wr16(bb_start_sdu + 5, w - 7u);
  printf("COACHZ pdp: start sent as %u bytes (baseband_start %d)\n", w, bb_start_try);
  return w;
}

// What a data format request or its answer says: numbers of the data path, nothing of the user's
static void bb_format_note(uint32_t service, const uint8_t *sdu, uint32_t n)
{
  static unsigned said;
  if (service != CBD_SVC_WDA || !cbd_sdu_ok(sdu, n) || cbd_rd16(sdu + 3) != CBD_WDA_SET_DATA_FORMAT || said++ >= 16) return;
  char t[240] = "";
  uint32_t o = 0;
  for (uint32_t at = 7u, end = 7u + cbd_rd16(sdu + 5); at < end && o + 24u < sizeof t; at += 3u + cbd_rd16(sdu + at + 1)) {
    const uint32_t l = cbd_rd16(sdu + at + 1);
    o += (uint32_t)snprintf(t + o, sizeof t - o, " %02x=%x", sdu[at], l >= 4u ? cbd_rd32(sdu + at + 3) : l ? sdu[at + 3] : 0u);
  }
  printf("COACHZ wda: format %s:%s\n", sdu[0] == 2 ? "answered" : "asked", t);
}

// A request for the modem, with the data port named as this modem has it.
static void bb_to_modem(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service == CBD_SVC_WDS) bb_pdp_note(r.local_port, r.cid, r.channel, sdu, r.len);
  bb_format_note(r.service, sdu, r.len);
  if (const uint32_t n = bb_start_fix(r, sdu)) {
    bb_queue_tx(r.local_port, r.node, r.port, bb_start_sdu, n);
    return;
  }
  // The data format is the data path's (the IPA endpoints are programmed for it), set by bb_data_step and not iOS's to choose.
  // CommCenter asks for QMAPv5 (9) at every start, as Apple's modems have it. This modem says success to that and turns QMAP off
  // (12=0 13=0 in its answer), and then never answers START_NETWORK. So iOS's request goes out with the format we run.
  if (r.service == CBD_SVC_WDA && cbd_sdu_ok(sdu, r.len) && sdu[0] == 0 && cbd_rd16(sdu + 3) == CBD_WDA_SET_DATA_FORMAT) {
    const uint32_t dap = bb_data.step == CBD_DONE && !bb_data.wda_error ? bb_data.dl_dap : cbd_daps[0];
    const uint32_t n = cbd_wda_set(bb_start_sdu, sizeof bb_start_sdu, cbd_rd16(sdu + 1), dap);
    if (n) {
      bb_queue_tx(r.local_port, r.node, r.port, bb_start_sdu, n);
      return;
    }
  }
  bb_sim_request(r, sdu);
  if (r.service == CBE_SVC_UIM && bb_esim.route_failed) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_INTERNAL, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    return;
  }
  if (r.service == CBE_SVC_UIM && bb_esim_in && bb_esim_resp &&
      (bb_esim.freeze || (!bb_esim.slots.known && r.len >= 7 && cbd_rd16(sdu + 3) == CBE_UIM_GET_CARD_STATUS))) {
    uint8_t *copy = bb_uim_count < BB_TX ? static_cast<uint8_t *>(IOMallocData(r.len)) : nullptr;
    if (copy) {
      memcpy(copy, sdu, r.len);
      const uint32_t slot = (bb_uim_head + bb_uim_count++) % BB_TX;
      bb_uim_held[slot] = { r.local_port, r.node, r.port, r.len, copy };
      bb_uim_cid[slot] = r.cid;
    } else {
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_DEVICE_IN_USE, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    }
    return;
  }
  const struct cbd_fix f = cbd_endpoint_fix(r.service, sdu, r.len, bb_fix, sizeof bb_fix);
  if (!f.len) {
    bb_queue_tx(r.local_port, r.node, r.port, sdu, r.len);
    return;
  }
  if (bb_endpoint_fixes++ < 8)
    printf("COACHZ baseband: data port: service %u message 0x%x endpoint %u/%u %s %u/%u\n", r.service, (uint32_t)(sdu[3] | sdu[4] << 8),
           f.before_type, f.before_interface, f.inserted ? "added as" : "now", CBD_EP_EMBEDDED, CBD_EP_INTERFACE);
  bb_queue_tx(r.local_port, r.node, r.port, bb_fix, f.len);
}

// HakiOS: what the modem says of the SIM, a line per change (states only: no ICCID, IMSI or AID).
static char bb_uim_text[320] = "COACHZ sim: no card status yet";   // the last one, repeated by the 30 s report: the log's ring forgets
static void bb_uim_say(void)
{
  const struct cbu_card &c = bb_uim.card;
  char (&line)[320] = bb_uim_text;
  uint32_t n = (uint32_t)snprintf(line, sizeof line, "COACHZ sim: GW sessions 0x%x 0x%x", c.primary, c.secondary);
  for (uint32_t i = 0; i < c.slots && n < sizeof line; i++)
    n += (uint32_t)snprintf(line + n, sizeof line - n, "; slot %u card %u error %u, %u apps, SIM type %u state %u PIN1 %u", i + 1,
                            c.slot[i].card, c.slot[i].error, c.slot[i].apps, c.slot[i].type, c.slot[i].state, c.slot[i].pin1);
  for (uint32_t i = 0; bb_esim.slots.known && i < bb_esim.slots.count && i < CBE_SLOTS && n < sizeof line; i++)
    n += (uint32_t)snprintf(line + n, sizeof line - n, "; physical %u present %u eUICC %u logical %u", i + 1, bb_esim.slots.present[i],
                            bb_esim.slots.is_euicc[i], bb_esim.slots.is_active[i] ? bb_esim.slots.logical_of[i] : 0u);
  if (bb_uim_lines++ < 40) printf("%s\n", line);
}

// (bb_lock held) boot-arg baseband_sim=0: only said, never activated
static void bb_uim_step(void)
{
  static int on = -1;
  if (!bb_uim.since || bb_esim.freeze) return;
  if (on < 0) {
    uint32_t value = 1;
    PE_parse_boot_argn("baseband_sim", &value, sizeof value);
    on = value != 0;
  }
  const struct cbq_server *server = cbq_server_find(&bb_qmux, CBE_SVC_UIM);
  if (!on || !server || bb_tx_count >= BB_TX) return;
  uint8_t sdu[64];
  const uint32_t n = cbu_provision(&bb_uim, bb_now_ms(), bb_uim.tries + 1u, sdu, sizeof sdu);
  if (!n) return;
  if (bb_uim_slot < 0 || !bb_qmux.client[bb_uim_slot].used) bb_uim_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, CBE_SVC_UIM);
  if (bb_uim_slot < 0) return;
  bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_uim_slot, server->node, server->port, sdu, n);
  printf("COACHZ sim: ready but in no GW session for %u s: made the primary one (try %u)\n", CBU_WAIT_MS / 1000u, bb_uim.tries);
}

// eSIM control runs on the same QRTR owner as the other QMI traffic (bb_lock held).
// Only explicit VINYL commands may switch slots or send an APDU. Idle discovery reads slot status.
static void bb_esim_step(void)
{
  if (!bb_esim_in || !bb_esim_resp) return;
  const struct cbq_server *server = cbq_server_find(&bb_qmux, CBE_SVC_UIM);
  if (!server) return;
  if (bb_esim_slot < 0) bb_esim_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, CBE_SVC_UIM);
  if (bb_esim_slot < 0) return;
  const uint32_t now = bb_now_ms();
  while (!bb_esim.freeze && !bb_esim.route_failed && (bb_esim.slots.known || (bb_esim.step == CBE_S_IDLE && bb_esim.txn)) &&
         bb_uim_count && bb_tx_count < BB_TX) {
    bb_tx &held = bb_uim_held[bb_uim_head];
    const uint32_t index = held.local_port - CBQ_PORT_BASE;
    if (index < CBQ_MAX_CLIENTS && bb_qmux.client[index].used && bb_qmux.client[index].service == CBE_SVC_UIM &&
        bb_qmux.client[index].cid == bb_uim_cid[bb_uim_head]) {
      bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = held;
    } else IOFreeData(held.data, held.len);
    bb_uim_head = (bb_uim_head + 1) % BB_TX; bb_uim_count--;
  }
  for (uint32_t i = 0; i < CBE_JOBS; i++) {
    struct cbe_job *j = &bb_esim.job[i];
    if (j->state && cbq_client_find(&bb_qmux, j->channel, CBE_SVC_VINYL, j->cid) < 0) {
      if ((int)i == bb_esim.active) cbe_finish(&bb_esim, 1, CBE_R_INACTIVE, 0, now);
      else j->state = CBE_J_FREE;
    }
  }
  if (bb_esim.session && bb_esim.active < 0 &&
      cbq_client_find(&bb_qmux, bb_esim.session_channel, CBE_SVC_VINYL, bb_esim.session_cid) < 0)
    cbe_session_release(&bb_esim, now, 2);
  cbe_tick(&bb_esim, now);
  if (bb_esim.req_len) {
    const uint32_t queued = bb_tx_count;
    bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_esim_slot, server->node, server->port, bb_esim.req, bb_esim.req_len);
    if (bb_tx_count != queued) bb_esim.req_len = 0;
  }
  for (uint32_t i = 0; i < 4 && bb_esim.done_pending; i++) {
    const struct cbe_job *done = &bb_esim.done;
    if (cbq_client_find(&bb_qmux, done->channel, CBE_SVC_VINYL, done->cid) < 0) {
      if (bb_esim.step == CBE_S_IDLE) bb_esim.done_pending = 0;
      break;
    }
    const uint32_t channel = done->channel ? CBH_QMUX2 : CBH_QMUX1;
    if (bb_ch[channel].count == BB_QUEUE) break;
    const uint32_t chunk = bb_esim.done_chunk, pending = bb_esim.done_pending, queued = bb_ch[channel].count;
    uint8_t qmux = 0;
    const uint32_t n = cbe_output(&bb_esim, &qmux, bb_out, sizeof bb_out);
    if (!n) break;
    bb_push(channel, bb_out, n);
    if (bb_ch[channel].count == queued) { bb_esim.done_chunk = chunk; bb_esim.done_pending = (uint8_t)pending; break; }
  }
  struct cbe_event event;
  while (cbe_take_event(&bb_esim, &event))
    printf("COACHZ baseband: esim event %u a%u b%u c%u d%u e%u\n", event.kind, event.a, event.b, event.c, event.d, event.e);
}

// The activation indication (coachz_bb_data.h) to the BSP client that registered, with slot one's ICCID and IMSI once the card gave them.
static uint8_t bb_iccid[CBD_ICCID_BYTES], bb_imsi[CBD_IMSI_BYTES], bb_iccid_known, bb_imsi_known, bb_act_known, bb_act_channel, bb_act_cid;
static void bb_activation_indicate(void)
{
  if (!bb_act_known) return;
  uint8_t tlvs[CBD_ACTIVATION_SIM_TLVS];
  const uint32_t t = cbd_activation_state(tlvs, sizeof tlvs, bb_iccid_known ? bb_iccid : nullptr, bb_imsi_known ? bb_imsi : nullptr);
  const uint32_t n = cbq_private_indication(CBD_BSP_ACTIVATION_REGISTER, CBD_SVC_BSP, bb_act_cid, tlvs, t, bb_out, sizeof bb_out);
  if (n) bb_push(bb_act_channel, bb_out, n);
}

// CommCenter's own EF_ICCID and EF_IMSI reads: the request's client, transaction and file, so the answer can be recognized. Never logged.
struct bb_sim_read { uint8_t used, channel, cid; uint16_t txn, file; };
static bb_sim_read bb_sim_reads[8];
static uint32_t bb_sim_next;
static void bb_sim_request(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service != CBD_SVC_UIM) return;
  const uint32_t file = cbd_uim_read_file(sdu, r.len);
  if (file != CBD_EF_ICCID && file != CBD_EF_IMSI) return;
  bb_sim_reads[bb_sim_next++ % 8] = { 1, r.channel, r.cid, cbd_rd16(sdu + 1), (uint16_t)file };
}
static void bb_sim_answer(const struct cbq_result &r, const uint8_t *sdu, uint32_t n)
{
  if (r.service != CBD_SVC_UIM || n < 7u || sdu[0] != 2u || cbd_rd16(sdu + 3) != CBD_UIM_READ_TRANSPARENT) return;
  for (auto &q : bb_sim_reads) {
    if (!q.used || q.channel != r.channel || q.cid != r.cid || q.txn != cbd_rd16(sdu + 1)) continue;
    q.used = 0;
    uint8_t ef[16], value[CBD_ICCID_BYTES];
    const uint32_t len = cbd_uim_read_content(sdu, n, ef, sizeof ef);
    const bool iccid = q.file == CBD_EF_ICCID;
    if (iccid ? !cbd_iccid_from_ef(ef, len, value) : !cbd_imsi_from_ef(ef, len, value)) return;
    uint8_t *have = iccid ? bb_iccid : bb_imsi, *known = iccid ? &bb_iccid_known : &bb_imsi_known;
    const uint32_t size = iccid ? CBD_ICCID_BYTES : CBD_IMSI_BYTES;
    if (*known && !memcmp(value, have, size)) return;
    memcpy(have, value, size); *known = 1;
    printf("COACHZ baseband: slot one %s read from the card, activation indication %s\n", iccid ? "ICCID" : "IMSI",
           bb_act_known ? "sent again with it" : "waits for registration");
    bb_activation_indicate();
    return;
  }
}

// A private request the bridge answers itself: 1 when it did.
static int bb_private_answer(uint32_t channel, const struct cbq_result &r, const uint8_t *sdu)
{
  const uint32_t message = (uint32_t)(sdu[3] | sdu[4] << 8);
  if (r.service == CBE_SVC_VINYL) {
    const uint32_t n = bb_esim_in && bb_esim_resp ?
      cbe_host(&bb_esim, r.channel, r.cid, sdu, r.len, bb_out, sizeof bb_out, bb_now_ms()) :
      cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_NO_MEMORY, nullptr, 0, bb_out, sizeof bb_out);
    if (!n) return 0;
    if (n != CBE_DEFERRED) bb_push(channel, bb_out, n);
    return 1;
  }
  // The mute button: the DSP carries the call's sound here, so it mutes (board/sm7150_adsp.c).
  const int muted = cbv_set_mute(r.service, sdu, r.len);
  if (muted >= 0 && hakios_voice_mute) {
    hakios_voice_mute(muted != 0);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    return 1;
  }
  // Carrier bundle files (coachz_bb_data.h): accepted and dropped, each segment acknowledged with the next segment number.
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_SEND_FILE) {
    struct cbd_file_segment f;
    if (!cbd_bsp_file_segment(sdu, r.len, &f)) return 0;
    uint8_t tlvs[8];
    const uint32_t t = cbd_bsp_file_answer(&f, tlvs, sizeof tlvs);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    if (f.segment + 1u == f.count) {
      // The file is complete: report it received as an Apple modem does (FileTransferStatus), or CommCenter times out after 22 s.
      uint8_t done[12];
      const uint32_t d = cbd_bsp_file_done(&f, done, sizeof done);
      const uint32_t m = cbq_private_indication(CBD_BSP_FILE_TRANSFER_STATUS, r.service, r.cid, done, d, bb_out, sizeof bb_out);
      if (m) bb_push(channel, bb_out, m);
      printf("COACHZ baseband: carrier file type %u taken (%u segments, last %u bytes), dropped, transfer status sent\n", f.type, f.count, f.bytes);
    }
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_CHIP_INFO) {
    uint8_t tlvs[12];
    const uint32_t t = cbd_bsp_chip_info(CBS_CHIP_ID, CBS_SERIAL, tlvs, sizeof tlvs);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_SET_CONFIG) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    printf("COACHZ baseband: baseband config (SetConfig) taken\n");
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_ACTIVATION_REGISTER) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, 0, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    bb_act_known = 1; bb_act_channel = (uint8_t)channel; bb_act_cid = r.cid;
    bb_activation_indicate();
    if (bb_activations++ < 4)
      printf("COACHZ baseband: activation register answered, state activated, slot one ICCID %s, IMSI %s\n", bb_iccid_known ? "included" : "not read yet",
             bb_imsi_known ? "included" : "not read yet");
    return 1;
  }
  return 0;
}

// One write from ABM on a channel, after its bytes were copied in.
static void bb_host_write(uint32_t channel, const uint8_t *data, uint32_t len)
{
  bb_channel *c = &bb_ch[channel];
  c->frames_in++;
  c->bytes_in += len;
  if (channel == CBH_SAHARA) {
    const enum cbs_state before = bb_sahara.state;
    for (uint32_t at = 0; at < len && bb_sahara.state != CBS_FAILED;) {
      struct cbs_out o;
      const uint32_t used = cbs_receive(&bb_sahara, data + at, len - at, &o);
      for (uint32_t i = 0; i < o.count; i++) bb_push(CBH_SAHARA, o.data[i], o.len[i]);
      if (!used) break;
      at += used;
    }
    if (bb_sahara.state != before && bb_sahara.state == CBS_COMMAND)
      printf("COACHZ baseband: sahara command mode\n");
    if (bb_sahara.state != before && (bb_sahara.state == CBS_FINISHED || bb_sahara.state == CBS_FAILED || bb_sahara.state == CBS_WAIT_DONE))
      printf("COACHZ baseband: sahara %s, image %u of %u (id 0x%x), host mode %u status %u, last command %u, %u requests, %llu bytes\n",
             bb_sahara.state == CBS_FINISHED ? "finished" : bb_sahara.state == CBS_FAILED ? "failed" : "image read",
             bb_sahara.image_index + 1, bb_sahara.image_count, bb_sahara.images[bb_sahara.image_index], bb_sahara.host_mode,
             bb_sahara.host_status, bb_sahara.last_command, bb_sahara.requests, bb_sahara.bytes);
    // The image runs: on Apple's boards the modem raises its reset-detect line now.
    if (bb_sahara.state != before && bb_sahara.state == CBS_FINISHED && cbc_alive(&bb_control)) bb_note(BB_MSG_ALIVE);
    return;
  }
  if (channel != CBH_QMUX1 && channel != CBH_QMUX2) return;   // counted above, nothing behind it yet
  const uint32_t qmux = channel == CBH_QMUX1 ? 0 : 1;
  bb_trace_frame("host", qmux + 1u, data, len);
  const struct cbq_result r = cbq_from_host(&bb_qmux, qmux, data, len, bb_out, sizeof bb_out);
  switch (r.kind) {
  case CBQ_TO_HOST:
    bb_push(channel, bb_out, r.len);
    // The first WDS client ABM takes: set the data port up as ModemManager does before its first bind.
    if (r.service == CBD_SVC_WDS && r.local_port && cbq_rd16(data + CBQ_HDR + 2) == CBQ_CTL_GET_CLIENT_ID) bb_data_start();
    if (bb_qmux.ctl_other != bb_ctl_logged) {
      bb_ctl_logged = bb_qmux.ctl_other;
      printf("COACHZ baseband: CTL message 0x%x accepted without action\n", (uint32_t)(data[CBQ_HDR + 2] | data[CBQ_HDR + 3] << 8));
    }
    break;
  case CBQ_TO_MODEM:
    // Apple's report configuration this modem's firmware does not know (coachz_bb_data.h): accepted here, not forwarded.
    if (cbd_vendor_reporting(r.service, data + CBQ_HDR, r.len)) {
      const uint32_t n = cbq_private_answer(data + CBQ_HDR, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      break;
    }
    {
      struct cbq_result shared = r;
      const uint32_t n = cbq_share_request(&bb_qmux, &shared, data + CBQ_HDR, bb_share, sizeof bb_share);
      if (n != 0) {
        const uint32_t at = (bb_qmux.txn_next - 1u) % CBQ_TXNS;
        bb_txn_ms[at] = bb_now_ms();
        bb_txn_said[at] = 0;
        bb_txn_counted[at] = 0;
        if (n != CBQ_JOINED) bb_sh_sent[bb_qmux.txn[at].shared % CBQ_SHARED]++;
      }
      if (n != CBQ_JOINED) bb_to_modem(shared, n ? bb_share : data + CBQ_HDR);
      // HakiOS: which modem transaction a shared request went out as (NAS 0x73 went unanswered: the bridge or the modem?)
      if (bb_trace_on() && n != 0 && r.service == 3u && r.len >= 5u && (uint32_t)(data[CBQ_HDR + 3] | data[CBQ_HDR + 4] << 8) == 0x73u)
        printf("COACHZ qmi: shared NAS 0x73 cid %u txn %u -> %s modem txn %u t %u\n", r.cid,
               (uint32_t)(data[CBQ_HDR + 1] | data[CBQ_HDR + 2] << 8), n == CBQ_JOINED ? "joined" : "sent as",
               n == CBQ_JOINED ? 0u : (uint32_t)(bb_share[1] | bb_share[2] << 8), bb_now_ms());
      if (bb_trace_on() && n != 0 && n != CBQ_JOINED && r.service == 3u && r.len >= 5u &&
          (uint32_t)(data[CBQ_HDR + 3] | data[CBQ_HDR + 4] << 8) == 0x73u)
        printf("COACHZ qmi: shared NAS 0x73 went from port 0x%x\n", shared.local_port);
      // HakiOS: a Bind Subscription (coachz_bb_qmux.h): its TLVs and the modem client it went to (with baseband_trace; a few a boot)
      if (bb_trace_on() && r.len >= 5u && cbq_bind_message(r.service, (uint32_t)(data[CBQ_HDR + 3] | data[CBQ_HDR + 4] << 8))) {
        char hex[3 * 12 + 1] = "";
        for (uint32_t i = 5, o = 0; i < r.len && i < 17u; i++, o += 3) snprintf(hex + o, sizeof hex - o, "%02x ", data[CBQ_HDR + i]);
        printf("COACHZ qmi: BIND svc %u cid %u [%s] -> %s port 0x%x t %u\n", r.service, r.cid, hex,
               n == CBQ_JOINED ? "joined" : n ? "shared" : "own", shared.local_port, bb_now_ms());
      }
    }
    break;
  case CBQ_PRIVATE: {
    const uint8_t *sdu = data + CBQ_HDR;
    if (bb_private_answer(channel, r, sdu)) break;
    bb_private_note(r.service, (uint32_t)(sdu[3] | sdu[4] << 8));
    const uint32_t n = cbq_private_unsupported(sdu, r.service, r.cid, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    break;
  }
  case CBQ_DROP:
    break;
  }
}

// ------------------------------------------------------------------ asynchronous completions
// IOUserClient::sendAsyncResult64 is a protected static; this never-instantiated subclass only forwards to it.
class CoachzBasebandAsync : public IOUserClient {
public:
  static IOReturn send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *args, UInt32 count)
  {
    return sendAsyncResult64(reference, result, args, count);
  }
};

static void bb_finish_read(bb_read *read, IOReturn result, const uint8_t *data, uint32_t len)
{
  io_user_reference_t args[1] = { 0 };
  if (data && read->memory) {
    const uint32_t n = len < read->len ? len : read->len;
    args[0] = read->memory->writeBytes(0, data, n);
    if (len > read->len) result = kIOReturnOverrun;
  }
  if (read->memory) {
    read->memory->complete();
    read->memory->release();
    read->memory = nullptr;
  }
  CoachzBasebandAsync::send(read->reference, result, args, 1);
}

static void bb_complete(thread_call_param_t, thread_call_param_t)
{
  for (;;) {
    bb_read read;
    bb_frame frame = { 0, nullptr };
    bool found = false;
    IOLockLock(bb_lock);
    for (uint32_t c = 0; c < CBH_PUBLISHED && !found; c++) {
      bb_channel *ch = &bb_ch[c];
      if (!ch->reads_waiting || !ch->count) continue;
      read = ch->reads[0];
      memmove(&ch->reads[0], &ch->reads[1], (--ch->reads_waiting) * sizeof ch->reads[0]);
      frame = bb_pop(c);
      found = true;
    }
    IOLockUnlock(bb_lock);
    if (!found) return;
    bb_finish_read(&read, kIOReturnSuccess, frame.data, frame.len);
    IOFreeData(frame.data, frame.len);
  }
}

// Every read a client has waiting ends with `result` (close, abort).
static void bb_abort_reads(uint32_t channel, void *owner, IOReturn result)
{
  bb_read ended[BB_READS];
  uint32_t n = 0;
  IOLockLock(bb_lock);
  bb_channel *ch = &bb_ch[channel];
  for (uint32_t i = 0; i < ch->reads_waiting;) {
    if (!owner || ch->reads[i].owner == owner) {
      ended[n++] = ch->reads[i];
      memmove(&ch->reads[i], &ch->reads[i + 1], (--ch->reads_waiting - i) * sizeof ch->reads[0]);
    } else {
      i++;
    }
  }
  IOLockWakeup(bb_lock, ch, false);
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < n; i++) bb_finish_read(&ended[i], result, nullptr, 0);
}

// ------------------------------------------------------------------ user memory
static uint8_t *bb_copy_in(task_t task, mach_vm_address_t address, uint32_t len)
{
  if (!len || len > BB_FRAME_MAX) return nullptr;
  IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, len, kIODirectionOut, task);
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(len));
  bool ok = memory && copy && memory->prepare() == kIOReturnSuccess;
  if (ok) {
    ok = memory->readBytes(0, copy, len) == len;
    memory->complete();
  }
  OSSafeReleaseNULL(memory);
  if (!ok && copy) {
    IOFreeData(copy, len);
    copy = nullptr;
  }
  return copy;
}

static bool bb_async(IOExternalMethodArguments *args) { return args->asyncWakePort != MACH_PORT_NULL && args->asyncReference; }

static void bb_reply(IOExternalMethodArguments *args, IOReturn result, uint32_t count, uint64_t a = 0, uint64_t b = 0)
{
  io_user_reference_t values[2] = { a, b };
  OSAsyncReference64 reference;
  memset(reference, 0, sizeof reference);
  memcpy(reference, args->asyncReference, sizeof(io_user_reference_t) *
         (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
  CoachzBasebandAsync::send(reference, result, values, count);
}

// ------------------------------------------------------------------ AppleBasebandPCIInterface
class AppleBasebandPCIUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandPCIUserClient)
  task_t fTask;
  uint32_t fChannel;
public:
  bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override
  {
    fTask = task;
    return IOUserClient::initWithTask(task, security, type, properties);
  }
  void setChannel(uint32_t channel) { fChannel = channel; }
  IOReturn clientClose() override
  {
    closeChannel();
    terminate();
    return kIOReturnSuccess;
  }
  void closeChannel()
  {
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    IOLockLock(bb_lock);
    if (bb_ch[fChannel].owner == this) bb_ch[fChannel].owner = nullptr;
    IOLockUnlock(bb_lock);
  }
  IOReturn write(IOExternalMethodArguments *args);
  IOReturn read(IOExternalMethodArguments *args);
  IOReturn readRegister(IOExternalMethodArguments *args);
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override;
};
OSDefineMetaClassAndStructors(AppleBasebandPCIUserClient, IOUserClient)

IOReturn AppleBasebandPCIUserClient::write(IOExternalMethodArguments *args)
{
  uint8_t *copy = nullptr;
  uint32_t len = 0;
  if (bb_async(args)) {
    if (args->scalarInputCount < 2) return kIOReturnBadArgument;
    len = (uint32_t)args->scalarInput[1];
    copy = bb_copy_in(fTask, args->scalarInput[0], len);
  } else if (args->structureInputDescriptor) {
    IOMemoryDescriptor *memory = args->structureInputDescriptor;
    len = (uint32_t)memory->getLength();
    copy = len && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
    bool ok = copy && memory->prepare() == kIOReturnSuccess;
    if (ok) {
      ok = memory->readBytes(0, copy, len) == len;
      memory->complete();
    }
    if (!ok && copy) {
      IOFreeData(copy, len);
      copy = nullptr;
    }
  } else if (args->structureInput && args->structureInputSize) {
    len = args->structureInputSize;
    copy = len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
    if (copy) memcpy(copy, args->structureInput, len);
  }
  if (!copy) return kIOReturnBadArgument;
  IOLockLock(bb_lock);
  bb_host_write(fChannel, copy, len);
  IOLockUnlock(bb_lock);
  IOFreeData(copy, len);
  if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 1, len);
  return kIOReturnSuccess;
}

IOReturn AppleBasebandPCIUserClient::read(IOExternalMethodArguments *args)
{
  if (bb_async(args)) {
    if (args->scalarInputCount < 2 || !args->scalarInput[1]) return kIOReturnBadArgument;
    bb_read r;
    memset(&r, 0, sizeof r);
    memcpy(r.reference, args->asyncReference, sizeof(io_user_reference_t) *
           (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
    r.len = (uint32_t)args->scalarInput[1];
    r.owner = this;
    r.memory = IOMemoryDescriptor::withAddressRange(args->scalarInput[0], r.len, kIODirectionIn, fTask);
    if (!r.memory || r.memory->prepare() != kIOReturnSuccess) {
      OSSafeReleaseNULL(r.memory);
      return kIOReturnVMError;
    }
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool queued = ch->reads_waiting < BB_READS;
    if (queued) ch->reads[ch->reads_waiting++] = r;
    if (queued && ch->count && bb_complete_call) thread_call_enter(bb_complete_call);
    IOLockUnlock(bb_lock);
    if (!queued) {
      r.memory->complete();
      r.memory->release();
      return kIOReturnNoResources;
    }
    return kIOReturnSuccess;
  }
  // synchronous: the next frame, waiting up to BB_SYNC_READ_SECONDS
  uint64_t deadline = 0;
  clock_interval_to_deadline(BB_SYNC_READ_SECONDS, kSecondScale, &deadline);
  IOLockLock(bb_lock);
  bb_channel *ch = &bb_ch[fChannel];
  int waited = THREAD_AWAKENED;
  while (!ch->count && ch->owner == this && waited == THREAD_AWAKENED)
    waited = IOLockSleepDeadline(bb_lock, ch, deadline, THREAD_INTERRUPTIBLE);
  bb_frame frame = bb_pop(fChannel);
  IOLockUnlock(bb_lock);
  if (!frame.data) return waited == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted;
  IOReturn result = kIOReturnSuccess;
  if (args->structureOutputDescriptor) {
    IOMemoryDescriptor *memory = args->structureOutputDescriptor;
    const uint32_t room = (uint32_t)memory->getLength(), n = frame.len < room ? frame.len : room;
    if (memory->prepare() == kIOReturnSuccess) {
      memory->writeBytes(0, frame.data, n);
      memory->complete();
      args->structureOutputDescriptorSize = n;
    } else {
      result = kIOReturnVMError;
    }
    if (frame.len > room) result = kIOReturnOverrun;
  } else if (args->structureOutput) {
    const uint32_t n = frame.len < args->structureOutputSize ? frame.len : args->structureOutputSize;
    memcpy(args->structureOutput, frame.data, n);
    if (frame.len > args->structureOutputSize) result = kIOReturnOverrun;
    args->structureOutputSize = n;
  } else {
    result = kIOReturnBadArgument;
  }
  IOFreeData(frame.data, frame.len);
  return result;
}

// IOABPClass::readRegister: one scalar, the register, and a structure output of the size asked for.
IOReturn AppleBasebandPCIUserClient::readRegister(IOExternalMethodArguments *args)
{
  if (args->scalarInputCount < 1) return kIOReturnBadArgument;
  const uint32_t reg = (uint32_t)args->scalarInput[0];   // pbl
  static uint32_t seen;
  if (reg < 32 && !(__atomic_fetch_or(&seen, 1u << reg, __ATOMIC_RELAXED) & (1u << reg)))
    printf("COACHZ baseband: %s register %u read, %u bytes\n", cbh_published[fChannel], reg,
           args->structureOutputDescriptor ? (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize);
  if (args->structureOutput && args->structureOutputSize) {
    cbs_read_register(reg, static_cast<uint8_t *>(args->structureOutput), args->structureOutputSize);
    return kIOReturnSuccess;
  }
  if (IOMemoryDescriptor *memory = args->structureOutputDescriptor) {
    const uint32_t size = (uint32_t)memory->getLength();
    if (!size || size > BB_FRAME_MAX) return kIOReturnBadArgument;
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(size));
    if (!data) return kIOReturnNoMemory;
    cbs_read_register(reg, data, size);
    IOReturn result = memory->prepare();
    if (result == kIOReturnSuccess) {
      memory->writeBytes(0, data, size);
      memory->complete();
      args->structureOutputDescriptorSize = size;
    }
    IOFreeData(data, size);
    return result;
  }
  return kIOReturnBadArgument;
}

// Selectors and shapes: coachz_bb_channels.h (libIOABP's IOConnectCall* sites).
IOReturn AppleBasebandPCIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                                                    OSObject *, void *)
{
  if (!args) return kIOReturnBadArgument;
  switch (selector) {
  case 0: {   // open
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool free_channel = !ch->owner || ch->owner == this;
    if (free_channel) {
      ch->owner = this;
      if (!ch->opens++) printf("COACHZ baseband: %s opened\n", cbh_published[fChannel]);
      if (fChannel == CBH_SAHARA && bb_boot_image_sent) {
        bb_boot_image_sent = false;
        bb_sahara_restart();
      }
    }
    IOLockUnlock(bb_lock);
    return free_channel ? kIOReturnSuccess : kIOReturnExclusiveAccess;
  }
  case 1:     // close
    closeChannel();
    return kIOReturnSuccess;
  case 2:
    return write(args);
  case 3:
    return read(args);
  case 4:     // sendImage (BHI): the modem is already running; the image is accepted and dropped
    printf("COACHZ baseband: %s sendImage %llu bytes dropped\n", cbh_published[fChannel], args->scalarInputCount > 1 ? args->scalarInput[1] : 0ull);
    IOLockLock(bb_lock);
    if (fChannel == CBH_PBL) bb_boot_image_sent = true;
    IOLockUnlock(bb_lock);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 2, args->scalarInputCount > 1 ? args->scalarInput[1] : 0, 0);
    return kIOReturnSuccess;
  case 5:
    return readRegister(args);
  case 6:     // abort channel: pending reads end
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 7:     // start channel
  case 9:     // map shared memory: nothing here reads it
  case 10:    // unmap
  case 12:    // deregister time event
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 11:    // register time event: none is ever sent
    return kIOReturnSuccess;
  default:    // 8 time sync: no time base behind this channel
    printf("COACHZ baseband: channel %s selector %u unsupported\n", cbh_published[fChannel], selector);
    return kIOReturnUnsupported;
  }
}

class AppleBasebandPCIInterface : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIInterface)
  uint32_t fChannel;
public:
  bool setup(uint32_t channel)
  {
    fChannel = channel;
    return setProperty(CBH_PROTOCOL_KEY, cbh_published[channel]);
  }
  // IOABPClass::start_nl puts ABPInterfaceProtocol straight in the IOServiceMatching dictionary. IOKit does not compare a key it does not know: the
  // family's matchPropertyTable does, and without it every client gets whichever channel comes first.
  bool matchPropertyTable(OSDictionary *table, SInt32 *score) override
  {
    return IOService::matchPropertyTable(table, score) && matchProtocol(table);
  }
  bool matchPropertyTable(OSDictionary *table) override
  {
    return IOService::matchPropertyTable(table) && matchProtocol(table);
  }
  bool matchProtocol(OSDictionary *table) const
  {
    OSString *wanted = OSDynamicCast(OSString, table->getObject(CBH_PROTOCOL_KEY));
    return !wanted || wanted->isEqualTo(cbh_published[fChannel]);
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) override
  {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    static uint32_t seen;
    if (!(__atomic_fetch_or(&seen, 1u << fChannel, __ATOMIC_RELAXED) & (1u << fChannel)))
      printf("COACHZ baseband: first user client on %s\n", cbh_published[fChannel]);
    AppleBasebandPCIUserClient *client = OSTypeAlloc(AppleBasebandPCIUserClient);
    if (!client) return kIOReturnNoMemory;
    client->setChannel(fChannel);
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
      client->release();
      return kIOReturnError;
    }
    if (!client->start(this)) {
      client->detach(this);
      client->release();
      return kIOReturnError;
    }
    *out = client;
    return kIOReturnSuccess;
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **out) override
  {
    return newUserClient(task, security, type, nullptr, out);
  }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIInterface, IOService)

// ------------------------------------------------------------------ AppleBasebandPCIControl
class AppleBasebandPCIControlUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandPCIControlUserClient)
  OSAsyncReference64 fLogs;
  bool fLogsPending;
public:
  void endLogs()
  {
    if (!fLogsPending) return;
    fLogsPending = false;
    io_user_reference_t none[1] = { 0 };
    CoachzBasebandAsync::send(fLogs, kIOReturnAborted, none, 1);
  }
  IOReturn clientClose() override
  {
    endLogs();
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    switch (selector) {
    case 0:   // open
    case 3:   // logger tune
      return kIOReturnSuccess;
    case 1:   // close
      endLogs();
      return kIOReturnSuccess;
    case 2:   // read logs: there are none; the request waits until close
      if (!bb_async(args) || fLogsPending) return kIOReturnBadArgument;
      memset(fLogs, 0, sizeof fLogs);
      memcpy(fLogs, args->asyncReference, sizeof(io_user_reference_t) *
             (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
      fLogsPending = true;
      return kIOReturnSuccess;
    default:
      return kIOReturnUnsupported;
    }
  }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControlUserClient, IOUserClient)

template <class Client>
static IOReturn bb_open(IOService *service, task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
{
  if (!out) return kIOReturnBadArgument;
  *out = nullptr;
  Client *client = OSTypeAlloc(Client);
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithTask(task, security, type, properties) || !client->attach(service)) {
    client->release();
    return kIOReturnError;
  }
  if (!client->start(service)) {
    client->detach(service);
    client->release();
    return kIOReturnError;
  }
  *out = client;
  return kIOReturnSuccess;
}

class AppleBasebandPCIControl : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIControl)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    static uint32_t seen;
    if (!__atomic_exchange_n(&seen, 1, __ATOMIC_RELAXED)) printf("COACHZ baseband: first user client on AppleBasebandPCIControl\n");
    return bb_open<AppleBasebandPCIControlUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControl, IOService)

// ------------------------------------------------------------------ AppleBaseband
class AppleBasebandUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandUserClient)
public:
  IOReturn clientClose() override
  {
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    uint64_t out[4] = { 0 };
    uint32_t nout = args->scalarOutputCount < 4 ? args->scalarOutputCount : 4;
    IOLockLock(bb_lock);
    const uint8_t was_in_reset = bb_control.in_reset;
    const int result = cbc_call(&bb_control, selector, args->scalarInput, args->scalarInputCount, out, &nout);
    if (!was_in_reset && bb_control.in_reset) bb_note(BB_MSG_RESET_DETECTED);
    // A reset or power-on goes back to before SendImage: nothing greets until the next one.
    if (!result && (selector == CBC_RESET_MODEM || selector == CBC_POWERCYCLE || (selector == CBC_POWER && args->scalarInputCount && args->scalarInput[0]))) {
      bb_boot_image_sent = false;
      bb_flush(CBH_SAHARA);
    }
    IOLockUnlock(bb_lock);
    if (result == CBC_UNSUPPORTED) printf("COACHZ baseband: AppleBaseband selector %u unsupported\n", selector);
    // Board calls (power, reset, reset line, states) are few: with baseband_trace=1 each one is a line.
    if (bb_trace_on())
      printf("COACHZ board: selector %u in %u (0x%llx 0x%llx) -> 0x%x, out %u (0x%llx)\n", selector, args->scalarInputCount,
             args->scalarInputCount > 0 ? (unsigned long long)args->scalarInput[0] : 0ull, args->scalarInputCount > 1 ? (unsigned long long)args->scalarInput[1] : 0ull,
             (unsigned)result, nout, nout ? (unsigned long long)out[0] : 0ull);
    for (uint32_t i = 0; i < nout; i++) args->scalarOutput[i] = out[i];
    args->scalarOutputCount = nout;
    return result;
  }
};
OSDefineMetaClassAndStructors(AppleBasebandUserClient, IOUserClient)

class AppleBaseband : public IOService {
  OSDeclareDefaultStructors(AppleBaseband)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    return bb_open<AppleBasebandUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleBaseband, IOService)

static void bb_notify(thread_call_param_t, thread_call_param_t)
{
  for (;;) {
    IOLockLock(bb_lock);
    uint32_t type = 0;
    const bool have = bb_notes_count != 0;
    if (have) {
      type = bb_notes[0];
      for (uint32_t i = 1; i < bb_notes_count; i++) bb_notes[i - 1] = bb_notes[i];
      bb_notes_count--;
    }
    IOService *board = bb_board;
    IOLockUnlock(bb_lock);
    if (!have) return;
    if (board) board->messageClients(type);
  }
}

#include "coachz_bb_pdp.cpp"

// ------------------------------------------------------------------ the data plane's kernel services
// ABM's data::TransportService calls ApplePDPHelperInterface::getInstance()->enableMetadataTrailer() without a null check, and getInstance
// is null without an AppleIPAppender service to open. ApplePDPHelper picks its variant by which PDP manager is registered; this is the Mav
// one. Nothing is behind them until pdp_ip exists: every AppleIPAppender method (0 addFlow ... 20 registerFilterRuleCallBack, libApplePDPHelper)
// succeeds with zeroed outputs, and the first use of each selector is logged.
class AppleIPAppenderUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleIPAppenderUserClient)
public:
  IOReturn clientClose() override
  {
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    // Capture the first call shape for each helper operation, including the traffic gate.
    // Payloads can contain network identities. Record only sizes and counts.
    static uint32_t shapes_seen;
    if (selector < 32 && !(__atomic_fetch_or(&shapes_seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ pdp: appender selector %u scalar-in %u scalar-out %u struct-in %llu struct-out %llu descriptor-in %llu descriptor-out %llu\n",
        selector, args->scalarInputCount, args->scalarOutputCount,
        static_cast<unsigned long long>(args->structureInputSize), static_cast<unsigned long long>(args->structureOutputSize),
        static_cast<unsigned long long>(args->structureInputDescriptor ? args->structureInputDescriptor->getLength() : 0),
        static_cast<unsigned long long>(args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength() : 0));
    if (selector == 16) {
      if (args->scalarInputCount != 2) return kIOReturnBadArgument;
      return bb_pdp_block(static_cast<uint32_t>(args->scalarInput[0]), static_cast<uint32_t>(args->scalarInput[1]));
    }
    static uint32_t seen;
    if (selector < 32 && !(__atomic_fetch_or(&seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ baseband: AppleIPAppender selector %u answered with zeros\n", selector);
    for (uint32_t i = 0; i < args->scalarOutputCount; i++) args->scalarOutput[i] = 0;
    if (args->structureOutput && args->structureOutputSize) bzero(args->structureOutput, args->structureOutputSize);
    if (args->structureOutputDescriptor) args->structureOutputDescriptorSize = 0;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(AppleIPAppenderUserClient, IOUserClient)

class AppleIPAppender : public IOService {
  OSDeclareDefaultStructors(AppleIPAppender)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    return bb_open<AppleIPAppenderUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleIPAppender, IOService)

// libPCITransport's pci::event::PDPListener matches the base class, ApplePDPHelper the leaf and AppleBasebandPCIPDPManager.
class AppleBasebandPCIPDPManagerBase : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIPDPManagerBase)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManagerBase, IOService)

class AppleBasebandPCIPDPManager : public AppleBasebandPCIPDPManagerBase {
  OSDeclareDefaultStructors(AppleBasebandPCIPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManager, AppleBasebandPCIPDPManagerBase)

class AppleBasebandPCIMAVPDPManager : public AppleBasebandPCIPDPManager {
  OSDeclareDefaultStructors(AppleBasebandPCIMAVPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIMAVPDPManager, AppleBasebandPCIPDPManager)

// ------------------------------------------------------------------ publication and the Wi-Fi thread's entry points
template <class Service>
static Service *bb_publish(IOService *provider, uint32_t channel = ~0u)
{
  Service *service = OSTypeAlloc(Service);
  bool ok = service && service->init();
  if (ok && channel != ~0u) {
    AppleBasebandPCIInterface *interface = OSDynamicCast(AppleBasebandPCIInterface, service);
    ok = interface && interface->setup(channel);
  }
  ok = ok && service->attach(provider);
  if (ok && !service->start(provider)) {
    service->detach(provider);
    ok = false;
  }
  if (!ok) {
    OSSafeReleaseNULL(service);
    return nullptr;
  }
  service->registerService();
  return service;
}

// The modem's QRTR is up (GLINK started): publish the services ABM looks for. `send` and `del_client` run on the Wi-Fi thread only.
extern "C" void coachz_baseband_configure(int (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), void (*del_client)(uint32_t))
{
  if (!coachz_baseband_enabled() || bb_published) return;
  bb_init();
  bb_pdp_init();
  bb_send = send;
  bb_del_client = del_client;
  IOService *provider = IOService::getResourceService();
  int made = 0;
  AppleBaseband *board = provider ? bb_publish<AppleBaseband>(provider) : nullptr;
  made += board != nullptr;
  bb_board = board;
  AppleBasebandPCIControl *control = provider ? bb_publish<AppleBasebandPCIControl>(provider) : nullptr;
  made += control != nullptr;
  // HakiOS: the modem's boot stage, as AppleBasebandPCI keeps it in the control service's "bootstage" (abpBootStage,
  // a 32-bit number: libIOABP's IOABPControlClass::getLastKnownBootStage reads the property, and
  // TelephonyBasebandControllerIsBootStageDownABP takes anything below 2 for a modem that is down). Its QRTR is up
  // when this runs, so its firmware is in mission mode: 2. Without the property ABM's boot module took the
  // baseband for dead and never opened a channel.
  if (control) {
    OSNumber *stage = OSNumber::withNumber(2ULL, 32);
    control->setProperty("bootstage", stage);
    OSSafeReleaseNULL(stage);
  }
  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) made += provider && bb_publish<AppleBasebandPCIInterface>(provider, c);
  made += provider && bb_publish<AppleBasebandPCIMAVPDPManager>(provider);
  made += provider && bb_publish<AppleIPAppender>(provider);
  bb_published = 1;
  printf("COACHZ baseband: %d of %u services published (AppleBaseband, AppleBasebandPCIControl, %u channels, the PDP manager, AppleIPAppender)\n", made, 4u + CBH_PUBLISHED, CBH_PUBLISHED);
}

extern "C" void coachz_baseband_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port)
{
  if (!coachz_baseband_enabled()) return;
  bb_init();
  IOLockLock(bb_lock);
  if (service == CBD_SVC_WDS) bb_ims_reset();   // (a restarted modem's)
  cbq_server_new(&bb_qmux, service, version_instance, node, port);
  IOLockUnlock(bb_lock);
}

extern "C" void coachz_baseband_del_server(uint32_t service, uint32_t node, uint32_t port)
{
  if (!bb_lock) return;
  IOLockLock(bb_lock);
  cbq_server_del(&bb_qmux, service, node, port);
  // the modem restarted (PDC gone): ask again once it is back, to see what it runs now (the selection is not repeated)
  if (service == 0x24 && bb_pdc_state == 1) {
    bb_pdc_state = 0;
    bb_pdc_slot = -1;
    bb_pdc_said = 0;
    bb_pdc_dsds_index = -1;
    bzero(bb_pdc_hw_id, sizeof bb_pdc_hw_id);
  }
  if (service == CBD_SVC_WDS) { bzero(bb_pdp_clients, sizeof bb_pdp_clients); bb_ims_reset(); }
  if (service == CBV_SVC_VOICE && hakios_voice_calls) hakios_voice_calls(false, 0);   // the modem is gone, its calls with it
  if (service == CBE_SVC_UIM) bzero(&bb_uim, sizeof bb_uim);
  IOLockUnlock(bb_lock);
}

// QRTR data for one of the bridge's client ports: 1 when the port is the bridge's.

// Calls: the DSP carries their sound (board/sm7150_adsp.c); it is told when the modem's word changes. Never waits.
static void bb_calls(uint32_t service, const uint8_t *sdu, uint32_t n)
{
  uint32_t states = 0;
  const int sound = cbv_calls(service, sdu, n, &states);
  if (sound >= 0 && hakios_voice_calls) hakios_voice_calls(sound != 0, states);
}

static bool bb_ims_client(uint32_t port)
{
  if (bb_ims_on != 1) return false;
  for (int slot : bb_ims_slot) if (slot >= 0 && port == CBQ_PORT_BASE + (uint32_t)slot) return true;
  return false;
}

// One QMI message for one of ABM's clients (its own port), under bb_lock.
static void bb_from_modem(uint32_t dst_port, uint32_t src_node, const void *body, uint32_t size)
{
  const struct cbq_result r = cbq_from_modem(&bb_qmux, dst_port, src_node, static_cast<const uint8_t *>(body), size, bb_out, sizeof bb_out);
  if (r.kind == CBQ_TO_HOST && r.channel == CBQ_INTERNAL) {
    bb_trace("int-rx", 0, r.service, r.cid, static_cast<const uint8_t *>(body), size);
    if (bb_pdc_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_pdc_slot) {
      bb_pdc_answer(static_cast<const uint8_t *>(body), size);
    } else if (bb_uim_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_uim_slot) {
      const uint8_t *a = static_cast<const uint8_t *>(body);
      if (cbd_sdu_ok(a, size) && a[0] == CBQ_QMI_RESPONSE && cbd_rd16(a + 3) == CBU_PROVISION)
        printf("COACHZ sim: activation answered, error %u\n", cbd_error(a, size));
    } else if (bb_esim_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_esim_slot) {
      cbe_answer(&bb_esim, static_cast<const uint8_t *>(body), size, bb_now_ms());
    } else if (bb_ims_client(dst_port)) {
      cbi_from_modem(&bb_ims, r.service, 0, 0, static_cast<const uint8_t *>(body), size, bb_now_ms());
    } else if (cbd_answer(&bb_data, r.service, static_cast<const uint8_t *>(body), size)) bb_data_step();
  } else if (r.kind == CBQ_TO_HOST) {
    if (r.service == CBD_SVC_WDS) bb_pdp_note(dst_port, r.cid, r.channel, static_cast<const uint8_t *>(body), size);
    bb_format_note(r.service, static_cast<const uint8_t *>(body), size);
    bb_calls(r.service, static_cast<const uint8_t *>(body), size);
    // Another SIM's calls are not this client's (cbq_voice_bound)
    const uint32_t instead = cbq_voice_bound(&bb_qmux, dst_port, static_cast<const uint8_t *>(body), size, bb_fix, sizeof bb_fix);
    if (instead == CBQ_NOT_ITS_CALL) return;
    if (instead) {
      cbq_frame_header(bb_out, instead, r.service, r.cid);
      memcpy(bb_out + CBQ_HDR, bb_fix, instead);
      bb_push(r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, CBQ_HDR + instead);
      return;
    }
    // A temporary eUICC card-status indication is not the restored logical SIM.
    const uint8_t *sdu = static_cast<const uint8_t *>(body);
    if (bb_esim.freeze && r.service == CBE_SVC_UIM && size >= 7 &&
        sdu[0] == CBQ_QMI_INDICATION && cbd_rd16(sdu + 3) == 0x32u) {
      return;
    }
    if (r.service == CBE_SVC_UIM && cbu_note(&bb_uim, sdu, size, bb_now_ms())) bb_uim_say();
    const uint32_t fixed = cbe_card_status_fix(&bb_esim, r.service,
      static_cast<const uint8_t *>(body), size, bb_fix, sizeof bb_fix);
    if (fixed) {
      cbq_frame_header(bb_out, fixed, r.service, r.cid);
      memcpy(bb_out + CBQ_HDR, bb_fix, fixed);
      bb_push(r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, CBQ_HDR + fixed);
    } else bb_push(r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, r.len);
    bb_sim_answer(r, sdu, size);   // after the answer itself: bb_activation_indicate reuses bb_out
  }
}

extern "C" int coachz_baseband_qrtr(uint32_t dst_port, uint32_t src_node, uint32_t src_port, const void *body, uint32_t size)
{
  if (dst_port == CBI_PORT_DCM || dst_port == CBI_PORT_RTP) {   // the modem's IMS asks us
    if (!bb_lock || !coachz_baseband_ims()) return 1;
    IOLockLock(bb_lock);
    cbi_from_modem(&bb_ims, dst_port == CBI_PORT_DCM ? CBI_SVC_DCM : CBI_SVC_RTP, src_node, src_port, static_cast<const uint8_t *>(body), size, bb_now_ms());
    IOLockUnlock(bb_lock);
    return 1;
  }
  if (dst_port < CBQ_PORT_BASE || dst_port >= CBQ_SHARED_BASE + CBQ_SHARED) return 0;
  if (!bb_lock) return 1;
  IOLockLock(bb_lock);
  if (dst_port < CBQ_SHARED_BASE) {
    bb_from_modem(dst_port, src_node, body, size);
  } else if (size <= sizeof bb_share) {
    // A shared modem client: each client it is for gets the message as from its own port, with its own transaction.
    uint8_t slots[CBQ_MAX_CLIENTS];
    uint16_t txns[CBQ_MAX_CLIENTS];
    const uint32_t n = cbq_shared_targets(&bb_qmux, dst_port, static_cast<const uint8_t *>(body), size, slots, txns, CBQ_MAX_CLIENTS);
    // HakiOS: a modem answer on a shared port that no waiting request takes is lost to ABM (an ATCS timeout and a reset
    // ~10 s later): said with baseband_trace (an error path).
    if (n == 0 && bb_trace_on() && size >= 7u && static_cast<const uint8_t *>(body)[0] == CBQ_QMI_RESPONSE) {
      const uint8_t *b = static_cast<const uint8_t *>(body);
      printf("COACHZ qmi: shared port %u: answer msg 0x%x txn %u matches no request (%u lost so far) t %u\n", dst_port,
             (uint32_t)(b[3] | b[4] << 8), (uint32_t)(b[1] | b[2] << 8), bb_qmux.txn_lost, bb_now_ms());
    }
    // HakiOS: a request already named UNANSWERED that is answered after all: how late (with baseband_trace; once per txn)
    if (n != 0 && bb_trace_on() && size >= 7u) {
      const uint8_t *b = static_cast<const uint8_t *>(body);
      const uint32_t modem_txn = (uint32_t)(b[1] | b[2] << 8), shared = dst_port - CBQ_SHARED_BASE;
      for (uint32_t i = 0; i < CBQ_TXNS; i++) {
        const struct cbq_txn *t = &bb_qmux.txn[i];
        if (t->used && bb_txn_said[i] == 1 && t->shared == shared && t->modem_txn == modem_txn) {
          bb_txn_said[i] = 2;
          printf("COACHZ qmi: LATE answer shared %u msg 0x%x modem txn %u after %u ms (t %u)\n", shared,
                 (uint32_t)(b[3] | b[4] << 8), modem_txn, bb_now_ms() - bb_txn_ms[i], bb_now_ms());
        }
      }
    }
    if (n != 0 && size >= 1u && static_cast<const uint8_t *>(body)[0] == CBQ_QMI_RESPONSE)
      bb_sh_answered[(dst_port - CBQ_SHARED_BASE) % CBQ_SHARED]++;
    for (uint32_t i = 0; i < n; i++) {
      memcpy(bb_share, body, size);
      cbq_wr16(bb_share + 1, txns[i]);
      bb_from_modem(CBQ_PORT_BASE + slots[i], src_node, bb_share, size);
    }
  }
  IOLockUnlock(bb_lock);
  return 1;
}

// (with baseband_trace, at most once a second, under bb_lock)
static void bb_note_unanswered(void)
{
  static uint32_t last;
  static bool read;
  if (!read) {
    read = true;
    PE_parse_boot_argn("baseband_answer_ms", &bb_answer_ms, sizeof bb_answer_ms);
  }
  const uint32_t now = bb_now_ms();
  if (now - last < 1000u) return;
  last = now;
  for (uint32_t i = 0; i < CBQ_TXNS; i++) {
    const struct cbq_txn *t = &bb_qmux.txn[i];
    if (t->used && !bb_txn_counted[i] && now - bb_txn_ms[i] >= 5000u) {
      bb_txn_counted[i] = 1;
      bb_sh_silent[t->shared % CBQ_SHARED]++;
    }
  }
  for (uint32_t i = 0; bb_answer_ms != 0 && i < CBQ_TXNS; i++) {
    struct cbq_txn *t = &bb_qmux.txn[i];
    if (!t->used || now - bb_txn_ms[i] < bb_answer_ms) continue;
    t->used = 0;   // (a late answer finds no request and goes nowhere: CommCenter never sees two)
    const struct cbq_client *c = &bb_qmux.client[t->slot % CBQ_MAX_CLIENTS];
    if (!c->used || c->channel >= CBQ_CHANNELS) continue;
    const uint32_t size = cbq_private_message(CBQ_QMI_RESPONSE, t->host_txn, t->message, c->service, c->cid, CBE_ERR_INTERNAL, nullptr, 0, bb_out, sizeof bb_out);
    if (!size) continue;
    bb_push(c->channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, size);
    bb_answered_here++;
    for (auto &h : bb_here) {
      if (h.count && (h.message != t->message || h.service != c->service || h.sub != c->sub)) continue;
      h.message = t->message; h.service = c->service; h.sub = c->sub; h.count++;
      break;
    }
  }
  if (bb_trace_on()) {
    for (uint32_t i = 0, said = 0; i < CBQ_TXNS && said < 8u; i++) {
      const struct cbq_txn *t = &bb_qmux.txn[i];
      if (!t->used || bb_txn_said[i] || now - bb_txn_ms[i] < 5000u) continue;
      bb_txn_said[i] = 1;
      said++;
      printf("COACHZ qmi: UNANSWERED shared %u (port 0x%x) msg 0x%x modem txn %u, client slot %u txn %u, sent %u ms ago (t %u)\n",
             t->shared, CBQ_SHARED_BASE + t->shared, t->message, t->modem_txn, t->slot, t->host_txn, now - bb_txn_ms[i], bb_txn_ms[i]);
    }
  }
}

// On the Wi-Fi thread: QMI requests for the modem, then DEL_CLIENT for released clients.
extern "C" { volatile uint32_t g_coachz_bb_line; }   // where coachz_baseband_poll is (0: not in it): mpss_watch says it
#define BB_AT() (g_coachz_bb_line = __LINE__)
extern "C" void coachz_baseband_poll(void)
{
  if (!bb_lock || !bb_send) return;
  BB_AT();
  static bb_tx batch[BB_TX_BATCH], keep[BB_TX_BATCH];   // (this function runs on one thread only)
  uint32_t n = 0, released[16], r = 0, port;
  IOLockLock(bb_lock);
  BB_AT();
  bb_esim_step();
  BB_AT();
  bb_pdc_step();
  BB_AT();
  bb_uim_step();
  BB_AT();
  bb_ims_step();
  BB_AT();
  while (bb_tx_count && n < BB_TX_BATCH) {
    batch[n++] = bb_txq[bb_tx_head];
    bb_tx_head = (bb_tx_head + 1) % BB_TX;
    bb_tx_count--;
  }
  while (r < 16 && (port = cbq_next_release(&bb_qmux))) released[r++] = port;
  BB_AT();
  bb_note_unanswered();
  IOLockUnlock(bb_lock);
  BB_AT();
  // HakiOS: a message the transport can't take now goes back to the front, in order, for the next poll. Dropping it left
  // CommCenter's request unanswered (ATCS_TIMEOUT) and ABM reset the baseband. bb_send: 1 sent, 0 the transport is busy
  // (nothing more this time), -1 that destination is flow-controlled (QRTR RESUME_TX pending): its later messages wait
  // too, in order, and the others go.
  uint32_t kept = 0, held_node[16], held_port[16], held = 0;
  bool busy = false;
  for (uint32_t i = 0; i < n; i++) {
    bool wait = busy;
    for (uint32_t h = 0; !wait && h < held; h++) wait = held_node[h] == batch[i].node && held_port[h] == batch[i].port;
    int sent = 0;
    if (!wait) {
      sent = bb_send(batch[i].local_port, batch[i].node, batch[i].port, batch[i].data, batch[i].len);
      if (sent == 0) busy = true;
      if (sent < 0 && held < 16) { held_node[held] = batch[i].node; held_port[held++] = batch[i].port; }
    }
    if (sent > 0) IOFreeData(batch[i].data, batch[i].len);
    else keep[kept++] = batch[i];
  }
  if (kept) {
    IOLockLock(bb_lock);
    for (uint32_t i = kept; i > 0; i--) {
      bb_tx *m = &keep[i - 1];
      if (bb_tx_count == BB_TX) {   // full meanwhile: the newest queued message makes room
        bb_tx *last = &bb_txq[(bb_tx_head + bb_tx_count - 1) % BB_TX];
        IOFreeData(last->data, last->len);
        bb_tx_count--;
        bb_tx_dropped++;
      }
      bb_tx_head = (bb_tx_head + BB_TX - 1) % BB_TX;
      bb_txq[bb_tx_head] = *m;
      bb_tx_count++;
    }
    if (busy) bb_tx_waits++;
    IOLockUnlock(bb_lock);
  }
  for (uint32_t i = 0; i < r; i++) {
    if (bb_trace_on()) printf("COACHZ qmi: DEL_CLIENT port 0x%x t %u\n", released[i], bb_now_ms());
    if (bb_del_client) bb_del_client(released[i]);
  }
  BB_AT();
  bb_ims_packets();
  bb_pdp_poll();
  g_coachz_bb_line = 0;
}

extern "C" void coachz_baseband_data_poll(void)
{
  if (bb_lock && bb_published) bb_pdp_poll();
}

extern "C" void coachz_baseband_report(unsigned second)
{
  if (!bb_lock || !bb_published) return;
  bb_pdp_report(second);
  // the PDC probe's lines again, in the first ten reports after it ran (baseband_pdc=1)
  if (bb_pdc_kept && bb_pdc_reports < 10) {
    bb_pdc_reports++;
    for (uint32_t i = 0; i < bb_pdc_kept; i++) printf("%s", bb_pdc_lines[i]);
  }
  IOLockLock(bb_lock);
  uint32_t clients = 0, servers = 0;
  for (uint32_t i = 0; i < CBQ_MAX_CLIENTS; i++) clients += bb_qmux.client[i].used;
  for (uint32_t i = 0; i < CBQ_MAX_SERVERS; i++) servers += bb_qmux.server[i].present;
  printf("COACHZ baseband: %u s: %u QMI services, %u clients, dropped %u/%u, %u waits for the modem; sahara state %u, %u executes, %u requests; board calls %u (%u unsupported); data port step %u (DPM %u error 0x%x, WDA error 0x%x, downlink %d), %u endpoints named, %u activations\n",
         second, servers, clients, bb_qmux.dropped, bb_tx_dropped, bb_tx_waits, bb_sahara.state, bb_sahara.executes, bb_sahara.requests, bb_control.calls, bb_control.unsupported,
         bb_data.step, bb_data.has_dpm, bb_data.dpm_error, bb_data.wda_error, (int)bb_data.dl_dap, bb_endpoint_fixes, bb_activations);
  if (bb_pdc_mode) {   // baseband_pdc: the same summary in the loader's log (a modem restart takes Wi-Fi, so dmesg can't be read)
    char line[200];
    snprintf(line, sizeof line, "COACHZ baseband: %u s: %u services, %u clients, sahara state %u, data port step %u, pdc %u\n",
             second, servers, clients, bb_sahara.state, bb_data.step, bb_pdc_state);
    loader_log_line(line);
  }
  printf("COACHZ qmi: %u s: %u trace lines, %u held back by the budget\n", second, bb_trace_lines, bb_trace_held);
  // per service and binding (summed over the shared clients): sent/answered/silent 5 s+; ONE line, printed after the
  // lock is let go (this runs on the modem's thread: 16 lines here under bb_lock made ABM reset the modem ~18x in 7 min)
  char per_sub[512];
  uint32_t used = (uint32_t)snprintf(per_sub, sizeof per_sub, "COACHZ qmi: %u s: per binding sent/answered/silent:", second);
  for (uint32_t svc = 2; svc <= 5 && used < sizeof per_sub; svc++) {
    for (uint32_t sub = 0; sub < 4 && used < sizeof per_sub; sub++) {
      uint32_t sent = 0, answered = 0, silent = 0;
      for (uint32_t i = 0; i < CBQ_SHARED; i++)
        if (bb_qmux.shared[i].service == svc && bb_qmux.shared[i].sub == sub) {
          sent += bb_sh_sent[i]; answered += bb_sh_answered[i]; silent += bb_sh_silent[i];
        }
      if (sent)
        used += (uint32_t)snprintf(per_sub + used, sizeof per_sub - used, " %s%s %u/%u/%u", svc == 2 ? "dms" : svc == 3 ? "nas" : "wms",
                                   sub == 0 ? "-unbound" : sub == 1 ? "-b0" : sub == 2 ? "-b1" : "-b2", sent, answered, silent);
    }
  }
  // (and what the bridge answered itself, the modem silent: service:message/binding xTIMES)
  if (used < sizeof per_sub) used += (uint32_t)snprintf(per_sub + used, sizeof per_sub - used, "; answered here %u:", bb_answered_here);
  for (const auto &h : bb_here)
    if (h.count && used < sizeof per_sub)
      used += (uint32_t)snprintf(per_sub + used, sizeof per_sub - used, " %x:%x/%u x%u", h.service, h.message, h.sub, h.count);
  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) {
    const bb_channel *ch = &bb_ch[c];
    if (ch->opens)
      printf("COACHZ baseband: %s: opens %u, in %u frames %u bytes, out %u frames %u bytes, dropped %u, queued %u, reads waiting %u\n",
             cbh_published[c], ch->opens, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->frames_dropped, ch->count,
             ch->reads_waiting);
  }
  char sim[sizeof bb_uim_text];
  memcpy(sim, bb_uim_text, sizeof sim);
  const uint32_t tries = bb_uim.tries, lines = bb_uim_lines;
  IOLockUnlock(bb_lock);
  printf("%s\n%s (%u changes, %u activations)\n", per_sub, sim, lines, tries);
}

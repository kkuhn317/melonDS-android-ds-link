// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "usb_bridge.inc"

#include <android/log.h>
#include <arpa/inet.h>
#include <jni.h>
#include <linux/genetlink.h>
#include <linux/if_packet.h>
#include <linux/nl80211.h>
#include <time.h>

struct netlink_request {
    struct nlmsghdr header;
    struct genlmsghdr generic;
    uint8_t attrs[512];
};

static struct urb_pending *leftover_transfers;

static void put_attr(struct netlink_request *request, unsigned type,
                     const void *data, size_t len)
{
    size_t offset = NLMSG_ALIGN(request->header.nlmsg_len);
    struct nlattr *attr = (struct nlattr *)((uint8_t *)request + offset);
    attr->nla_type = type;
    attr->nla_len = NLA_HDRLEN + len;
    memcpy((uint8_t *)attr + NLA_HDRLEN, data, len);
    request->header.nlmsg_len = offset + NLA_ALIGN(attr->nla_len);
}

static struct netlink_request request_for(unsigned family, unsigned cmd)
{
    static atomic_uint sequence = 1;
    return (struct netlink_request) {
        .header = { .nlmsg_len = NLMSG_HDRLEN + GENL_HDRLEN, .nlmsg_type = family,
                    .nlmsg_flags = NLM_F_REQUEST | (family == GENL_ID_CTRL ? 0 : NLM_F_ACK),
                    .nlmsg_seq = atomic_fetch_add(&sequence, 1) },
        .generic = { .cmd = cmd, .version = 1 },
    };
}

static void put_u32(struct netlink_request *request, unsigned attr, uint32_t value)
{
    put_attr(request, attr, &value, sizeof(value));
}

static int exchange(int fd, struct netlink_request *request)
{
    struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
    long rc = lkl_sys_sendto(fd, request, request->header.nlmsg_len, 0,
                             (struct lkl_sockaddr *)&kernel, sizeof(kernel));
    if (rc < 0)
        return rc;
    union { struct nlmsghdr align; uint8_t data[8192]; } reply;
    for (int tries = 0; tries < 200; ++tries) {
        rc = lkl_sys_recvfrom(fd, reply.data, sizeof(reply.data), MSG_DONTWAIT, NULL, NULL);
        if (rc == -LKL_EAGAIN) {
            usleep(10000);
            continue;
        }
        if (rc < 0)
            return rc;
        int remaining = rc;
        for (struct nlmsghdr *msg = &reply.align; NLMSG_OK(msg, remaining);
             msg = NLMSG_NEXT(msg, remaining)) {
            if (msg->nlmsg_seq != request->header.nlmsg_seq)
                continue;
            if (msg->nlmsg_type == NLMSG_ERROR && NLMSG_PAYLOAD(msg, 0) >= sizeof(struct nlmsgerr))
                return ((struct nlmsgerr *)NLMSG_DATA(msg))->error;
            if (request->header.nlmsg_type != GENL_ID_CTRL ||
                msg->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN)
                continue;
            unsigned left = msg->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN;
            uint8_t *cursor = (uint8_t *)NLMSG_DATA(msg) + GENL_HDRLEN;
            while (left >= NLA_HDRLEN) {
                struct nlattr *item = (struct nlattr *)cursor;
                if (item->nla_len < NLA_HDRLEN || NLA_ALIGN(item->nla_len) > left)
                    break;
                if (item->nla_type == CTRL_ATTR_FAMILY_ID && item->nla_len >= NLA_HDRLEN + 2) {
                    uint16_t id;
                    memcpy(&id, cursor + NLA_HDRLEN, sizeof(id));
                    return id;
                }
                left -= NLA_ALIGN(item->nla_len);
                cursor += NLA_ALIGN(item->nla_len);
            }
        }
    }
    return -LKL_ETIMEDOUT;
}

static int netlink(int fd, unsigned family, unsigned cmd, int index,
                   unsigned attr, uint32_t value)
{
    struct netlink_request request = request_for(family, cmd);
    if (family == GENL_ID_CTRL) {
        const char name[] = "nl80211";
        put_attr(&request, CTRL_ATTR_FAMILY_NAME, name, sizeof(name));
    } else {
        put_u32(&request, NL80211_ATTR_IFINDEX, index);
        put_u32(&request, attr, value);
    }
    return exchange(fd, &request);
}

static int install_firmware(const uint8_t *data, size_t size)
{
    lkl_sys_mkdir("/lib", 0755);
    lkl_sys_mkdir("/lib/firmware", 0755);
    int mount = lkl_sys_mount("none", "/lib/firmware", "tmpfs", 0, NULL);
    if (mount < 0 && mount != -LKL_EBUSY)
        return mount;
    lkl_sys_mkdir("/lib/firmware/rtw88", 0755);
    int file = lkl_sys_open("/lib/firmware/rtw88/rtw8822b_fw.bin",
                            LKL_O_CREAT | LKL_O_WRONLY | LKL_O_TRUNC, 0644);
    if (file < 0)
        return file;
    long written = lkl_sys_write(file, (const char *)data, size);
    lkl_sys_close(file);
    return written == (long)size ? 0 : -LKL_EIO;
}

static int vhci_command(const char *name, const char *command)
{
    char path[128];
    snprintf(path, sizeof(path), "/sysfs/devices/platform/vhci_hcd.0/%s", name);
    int fd = lkl_sys_open(path, LKL_O_WRONLY, 0);
    if (fd < 0)
        return fd;
    int rc = lkl_sys_write(fd, command, strlen(command));
    lkl_sys_close(fd);
    return rc < 0 ? rc : 0;
}

static unsigned usb_negotiated_speed(int fd)
{
    int speed = ioctl(fd, _IO('U', 31)); // USBDEVFS_GET_SPEED
    if (speed == 2 || speed == 3 || speed == 5 || speed == 6)
        return speed;
    // Some Android kernels restrict GET_SPEED. A SuperSpeed EP0 descriptor
    // encodes the 512-byte control packet as 9 rather than a byte count.
    uint8_t descriptor[18];
    if (pread(fd, descriptor, sizeof(descriptor), 0) == sizeof(descriptor) &&
        descriptor[0] == sizeof(descriptor) && descriptor[1] == 1 && descriptor[7] == 9)
        return 5;
    return 3;
}

static void append_driver_log(char *result, size_t capacity)
{
    char log[16384];
    int count = lkl_sys_syslog(3, log, sizeof(log) - 1); // SYSLOG_ACTION_READ_ALL
    if (count <= 0)
        return;
    log[count] = 0;
    char *lines[12] = {0};
    unsigned found = 0;
    char *end;
    for (char *line = log; line && *line; line = end) {
        end = strchr(line, '\n');
        if (end)
            *end++ = 0;
        if (strstr(line, "usb ") || strstr(line, "rtw") || strstr(line, "vhci") ||
            strstr(line, "firmware"))
            lines[found++ % 12] = line;
    }
    size_t used = strlen(result);
    for (unsigned i = found > 12 ? found - 12 : 0; i < found && used + 1 < capacity; ++i) {
        const char *line = lines[i % 12];
        // The kernel syslog facility adds a severity prefix.
        if (line[0] == '<' && line[1] && line[2] == '>')
            line += 3;
        int written = snprintf(result + used, capacity - used, "\n%s", line);
        if (written < 0 || (size_t)written >= capacity - used)
            break;
        used += written;
    }
}

// Return the transmitter from an 802.11 beacon carrying DS multiplayer data.
static const uint8_t *ds_beacon(const uint8_t *packet, size_t size)
{
    static const uint8_t nintendo[] = {0x00, 0x09, 0xbf};
    if (size < 8 || packet[0] != 0)
        return NULL;
    size_t offset = packet[2] | ((size_t)packet[3] << 8);
    if (offset < 8 || offset + 36 > size || packet[offset] != 0x80)
        return NULL;
    for (size_t pos = offset + 36; pos + 2 <= size;) {
        size_t len = packet[pos + 1];
        if (pos + 2 + len > size)
            break;
        if (packet[pos] == 221 && len >= 54 && memcmp(packet + pos + 2, nintendo, 3) == 0)
            return packet + offset + 10;
        pos += 2 + len;
    }
    return NULL;
}

#include "join_test.h"
#include "live_radio.h"

static void hardware_lobby(int control, unsigned family, int index,
                           const uint8_t *beacon, size_t length, int join,
                           int udp, uint8_t channel,
                           char *result, size_t size)
{
    uint8_t head[56], tail[257], ssid[32] = {0};
    if (length < 36 || beacon[0] != 0x80) {
        snprintf(result, size, "The test beacon has an unexpected length.");
        return;
    }
    memcpy(head, beacon, 36);
    memset(head + 22, 0, 10); // The device sets the sequence and TSF.
    head[36] = 0; // The working AP hid its SSID.
    head[37] = 0;
    size_t head_size = 38, tail_size = 0;
    int found_vendor = 0;
    for (size_t pos = 36; pos + 2 <= length;) {
        unsigned tag = beacon[pos];
        size_t field_size = 2 + beacon[pos + 1];
        if (pos + field_size > length)
            break;
        if (tag == 1 || tag == 3) {
            if (head_size + field_size > sizeof(head))
                break;
            memcpy(head + head_size, beacon + pos, field_size);
            if (tag == 3 && field_size == 3)
                head[head_size + 2] = 1;
            head_size += field_size;
        } else if (tag == 221 && field_size >= 20 &&
                   memcmp(beacon + pos + 2, "\x00\x09\xbf\x00", 4) == 0) {
            memcpy(tail, beacon + pos, field_size);
            tail_size = field_size;
            memcpy(ssid, beacon + pos + 14, 6);
            found_vendor = 1;
        }
        pos += field_size; // The AP stack generates its own TIM.
    }
    unsigned interval = beacon[32] | ((unsigned)beacon[33] << 8);
    if (!interval || !found_vendor) {
        snprintf(result, size, "The test beacon is missing its interval or Nintendo data.");
        return;
    }

    int rc = lkl_if_set_mac(index, head + 10);
    int events = -1;
    const char *stage = "Set the test lobby MAC";
    if (rc < 0)
        goto error;
    stage = "Set hardware AP mode";
    rc = netlink(control, family, NL80211_CMD_SET_INTERFACE, index,
                 NL80211_ATTR_IFTYPE, NL80211_IFTYPE_AP);
    if (rc < 0)
        goto error;
    stage = "Enable the T4U radio";
    rc = lkl_if_up(index);
    if (rc < 0)
        goto error;
    if (join) {
        stage = "Open the join event socket";
        rc = lkl_sys_socket(LKL_AF_NETLINK, LKL_SOCK_RAW, NETLINK_GENERIC);
        if (rc < 0)
            goto error;
        events = rc;
        stage = "Register DSi authentication and association events";
        rc = register_join_events(events, family, index, udp >= 0);
        if (rc < 0)
            goto error;
    }
    struct netlink_request request = request_for(family, NL80211_CMD_START_AP);
    put_u32(&request, NL80211_ATTR_IFINDEX, index);
    put_u32(&request, NL80211_ATTR_WIPHY_FREQ, 2412);
    put_u32(&request, NL80211_ATTR_CHANNEL_WIDTH, NL80211_CHAN_WIDTH_20_NOHT);
    put_u32(&request, NL80211_ATTR_CENTER_FREQ1, 2412);
    put_u32(&request, NL80211_ATTR_BEACON_INTERVAL, interval);
    put_u32(&request, NL80211_ATTR_DTIM_PERIOD, 2);
    put_u32(&request, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
    put_u32(&request, NL80211_ATTR_HIDDEN_SSID, NL80211_HIDDEN_SSID_ZERO_LEN);
    put_attr(&request, NL80211_ATTR_SSID, ssid, sizeof(ssid));
    put_attr(&request, NL80211_ATTR_BEACON_HEAD, head, head_size);
    put_attr(&request, NL80211_ATTR_BEACON_TAIL, tail, tail_size);
    stage = "Start hardware beaconing";
    rc = exchange(control, &request);
    if (rc < 0)
        goto error;

    request = request_for(family, NL80211_CMD_SET_BSS);
    const uint8_t basic_rates[] = {2, 4}; // 1 and 2 Mbps, in 500 kbps units.
    put_u32(&request, NL80211_ATTR_IFINDEX, index);
    put_attr(&request, NL80211_ATTR_BSS_BASIC_RATES, basic_rates, sizeof(basic_rates));
    const int rate_result = exchange(control, &request);
    if (udp >= 0) {
        run_live_radio(events, control, family, index, udp, channel, result, size);
    } else if (join) {
        test_join(events, control, family, index, result, size);
    } else {
        for (unsigned seconds = 30; seconds > 0;)
            seconds = sleep(seconds);
    }

    request = request_for(family, NL80211_CMD_STOP_AP);
    put_u32(&request, NL80211_ATTR_IFINDEX, index);
    rc = exchange(control, &request);
    if (join) {
        lkl_sys_close(events);
        return;
    }
    if (rc < 0) {
        snprintf(result, size, "Hardware lobby ran on channel 1. Stop returned %d.", rc);
    } else if (rate_result < 0) {
        snprintf(result, size, "Hardware lobby ran for 30 seconds on channel 1. "
                 "Basic-rate setup returned %d.", rate_result);
    } else {
        snprintf(result, size, "Hardware lobby ran for 30 seconds on channel 1.");
    }
    return;
error:
    snprintf(result, size, "%s failed (%d).", stage, rc);
    if (events >= 0)
        lkl_sys_close(events);
}

static void scan(int index, const uint8_t *beacon, size_t length,
                 int join, int udp, uint8_t channel, char *result, size_t size)
{
    int control = lkl_sys_socket(LKL_AF_NETLINK, LKL_SOCK_RAW, NETLINK_GENERIC);
    int capture = -1;
    const char *stage = "Open nl80211";
    int rc = control;
    if (rc < 0)
        goto error;
    stage = "Find nl80211";
    int family = netlink(control, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, 0, 0, 0);
    rc = family;
    if (rc < 0)
        goto error;
    if (beacon) {
        hardware_lobby(control, family, index, beacon, length, join, udp, channel, result, size);
        goto done;
    }
    stage = "Set monitor mode";
    rc = netlink(control, family, NL80211_CMD_SET_INTERFACE, index,
                 NL80211_ATTR_IFTYPE, NL80211_IFTYPE_MONITOR);
    if (rc < 0)
        goto error;
    stage = "Enable the T4U radio";
    rc = lkl_if_up(index);
    if (rc < 0)
        goto error;
    stage = "Open the capture socket";
    const int protocol = htons(3); // ETH_P_ALL
    capture = lkl_sys_socket(LKL_AF_PACKET, LKL_SOCK_RAW, protocol);
    rc = capture;
    if (rc < 0)
        goto error;
    struct sockaddr_ll link = { .sll_family = AF_PACKET, .sll_protocol = protocol,
                                .sll_ifindex = index };
    stage = "Bind the capture socket";
    rc = lkl_sys_bind(capture, (struct lkl_sockaddr *)&link, sizeof(link));
    if (rc < 0)
        goto error;

    const unsigned channels[] = {7, 1, 13};
    unsigned frames = 0;
    unsigned tuned = 0;
    for (unsigned i = 0; i < sizeof(channels) / sizeof(channels[0]); ++i) {
        unsigned channel = channels[i];
        rc = netlink(control, family, NL80211_CMD_SET_WIPHY, index,
                     NL80211_ATTR_WIPHY_FREQ, 2407 + channel * 5);
        if (rc < 0) {
            __android_log_print(ANDROID_LOG_WARN, "DSLinkRadio", "Channel %u: %d", channel, rc);
            continue;
        }
        ++tuned;
        uint8_t packet[4096];
        for (unsigned tick = 0; tick < 300; ++tick) {
            for (unsigned batch = 0; batch < 32; ++batch) {
                long count = lkl_sys_recvfrom(capture, packet, sizeof(packet),
                                              MSG_DONTWAIT, NULL, NULL);
                if (count <= 0)
                    break;
                ++frames;
                const uint8_t *sender = ds_beacon(packet, count);
                if (sender) {
                    snprintf(result, size, "DS lobby beacon received on channel %u.\n"
                             "Sender: %02X:%02X:%02X:%02X:%02X:%02X",
                             channel, sender[0], sender[1], sender[2], sender[3], sender[4], sender[5]);
                    goto done;
                }
            }
            usleep(20000);
        }
    }
    snprintf(result, size, "T4U radio opened. Tuned %u of 3 channels and received %u frames. "
             "No DS lobby beacon found.", tuned, frames);
    goto done;
error:
    snprintf(result, size, "%s failed (%d).", stage, rc);
done:
    if (capture >= 0)
        lkl_sys_close(capture);
    if (control >= 0)
        lkl_sys_close(control);
    lkl_if_down(index);
}

static int t3u_register_sample(int fd, uint32_t *value)
{
    uint8_t data[4] = {0};
    struct control_request transfer = {
        .request_type = 0xc0, .request = 5, .value = 0xf0,
        .length = sizeof(data), .timeout = 1000, .data = data,
    };
    int rc = ioctl(fd, _IOWR('U', 0, struct control_request), &transfer);
    if (rc < 0)
        return -errno;
    if (rc == sizeof(data))
        *value = data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
    return rc;
}

static jstring run_radio(JNIEnv *env, jint usb_fd, jbyteArray firmware,
                         jbyteArray beacon, jboolean join, int udp)
{
    static int initialized;
    char result[3600];
    struct bridge bridge = { .usbfs = usb_fd };
    fill_ep_types(&bridge);
    const int t3u = is_t3u_descriptor(bridge.descriptors, bridge.descriptor_length);
    uint32_t before_value = 0, after_value = 0;
    int before_boot = 0, after_boot = 0;
    if (t3u)
        before_boot = t3u_register_sample(usb_fd, &before_value);
    if (!initialized) {
        if (lkl_init(&lkl_host_ops) < 0 ||
            lkl_start_kernel("mem=128M loglevel=4 rtw88_usb.switch_usb_mode=0") < 0)
            return (*env)->NewStringUTF(env, "Could not start the in-app radio driver.");
        lkl_mount_fs("sysfs");
        jbyte *bytes = (*env)->GetByteArrayElements(env, firmware, NULL);
        if (!bytes)
            return NULL;
        int rc = install_firmware((const uint8_t *)bytes, (*env)->GetArrayLength(env, firmware));
        (*env)->ReleaseByteArrayElements(env, firmware, bytes, JNI_ABORT);
        if (rc < 0) {
            snprintf(result, sizeof(result), "Could not stage the T4U firmware (%d).", rc);
            return (*env)->NewStringUTF(env, result);
        }
        initialized = 1;
    }

    if (t3u)
        after_boot = t3u_register_sample(usb_fd, &after_value);
    pthread_mutex_init(&bridge.wlock, NULL);
    pthread_mutex_init(&bridge.llock, NULL);
    atomic_init(&bridge.stopping, 0);
    atomic_init(&bridge.beacon_usb_ok, 0);
    atomic_init(&bridge.beacon_usb_error, 0);
    atomic_init(&bridge.cached_descriptors, 0);
    atomic_init(&bridge.reused_config, 0);
    atomic_init(&bridge.sync_control_ok, 0);
    atomic_init(&bridge.sync_control_errors, 0);
    atomic_init(&bridge.bulk_trace_count, 0);
    atomic_init(&bridge.game_usb_ok, 0);
    atomic_init(&bridge.game_usb_error, 0);
    atomic_init(&bridge.last_game_usb_error, 0);
    int pair[2];
    int rc = lkl_sys_socketpair(LKL_AF_UNIX, LKL_SOCK_STREAM, 0, pair);
    if (rc < 0)
        return (*env)->NewStringUTF(env, "Could not create the in-app USB connection.");
    bridge.sock = pair[1];
    pthread_t reaper, rx;
    int reap_started = pthread_create(&reaper, NULL, reap_thread, &bridge) == 0;
    int rx_started = reap_started && pthread_create(&rx, NULL, rx_thread, &bridge) == 0;
    int attached = 0;
    if (!rx_started) {
        snprintf(result, sizeof(result), "Could not start the USB transfer threads.");
        goto cleanup;
    }
    unsigned speed = usb_negotiated_speed(usb_fd);
    const unsigned port = speed >= 5 ? 8 : 0; // LKL has eight ports per root hub.
    char attach[64], detach[12];
    snprintf(attach, sizeof(attach), "%u %d 65538 %u", port, pair[0], speed);
    snprintf(detach, sizeof(detach), "%u", port);
    rc = vhci_command("attach", attach);
    if (rc < 0) {
        snprintf(result, sizeof(result), "Could not attach the T4U to the driver (%d).", rc);
        goto cleanup;
    }
    attached = 1;
    int index = -1;
    for (int i = 0; i < 100 && index <= 0 && (udp < 0 || !atomic_load(&live_stop)); ++i) {
        for (unsigned n = 0; n < 8 && index <= 0; ++n) {
            char name[12];
            snprintf(name, sizeof(name), "wlan%u", n);
            index = lkl_ifname_to_ifindex(name);
        }
        if (index <= 0)
            usleep(100000);
    }
    if (index > 0) {
        if (udp >= 0) {
            uint8_t live_beacon[MP_MAX_FRAME], channel;
            size_t length = wait_live_beacon(udp, live_beacon, &channel);
            if (length)
                scan(index, live_beacon, length, 1, udp, channel, result, sizeof(result));
            else
                snprintf(result, sizeof(result), "USB DS Link stopped before opening a Mario vs. Luigi lobby.");
        } else if (beacon) {
            jbyte bytes[106];
            jsize length = (*env)->GetArrayLength(env, beacon);
            if (length == sizeof(bytes)) {
                (*env)->GetByteArrayRegion(env, beacon, 0, length, bytes);
                scan(index, (const uint8_t *)bytes, length, join, -1, 0, result, sizeof(result));
            } else {
                snprintf(result, sizeof(result), "The test beacon asset has an unexpected length.");
            }
        } else {
            scan(index, NULL, 0, 0, -1, 0, result, sizeof(result));
        }
    } else {
        snprintf(result, sizeof(result), "USB speed code %u. The driver did not create a Wi-Fi interface within 10 seconds.", speed);
        append_driver_log(result, sizeof(result));
    }

cleanup:
    if (attached)
        vhci_command("detach", detach);
    lkl_sys_shutdown(pair[1], SHUT_RDWR);
    if (rx_started)
        pthread_join(rx, NULL);
    atomic_store(&bridge.stopping, 1);
    if (reap_started)
        pthread_join(reaper, NULL);
    if (udp >= 0 && t3u) {
        size_t used_chars = strlen(result);
        snprintf(result + used_chars, sizeof(result) - used_chars,
                 "\nT3U synchronous game USB: %u completed, %u failed. Last USB error: %d.",
                 atomic_load(&bridge.game_usb_ok), atomic_load(&bridge.game_usb_error),
                 atomic_load(&bridge.last_game_usb_error));
    }
    if (beacon) {
        size_t used_chars = strlen(result);
        snprintf(result + used_chars, sizeof(result) - used_chars,
                 "\nMatching USB template transfers: %u completed, %u failed."
                 "\nDescriptor reads answered from cache: %u."
                 "\nConfiguration reused: %u. Synchronous USB control: %u completed, %u failed.",
                 atomic_load(&bridge.beacon_usb_ok), atomic_load(&bridge.beacon_usb_error),
                 atomic_load(&bridge.cached_descriptors), atomic_load(&bridge.reused_config),
                 atomic_load(&bridge.sync_control_ok), atomic_load(&bridge.sync_control_errors));
        if (t3u) {
            if (atomic_load(&bridge.sync_control_errors)) {
                used_chars = strlen(result);
                snprintf(result + used_chars, sizeof(result) - used_chars,
                         "\nFirst control failure after %u successes: %02x:%02x value %04x len %u: %d.",
                         bridge.first_control_error.after_ok, bridge.first_control_error.type,
                         bridge.first_control_error.request, bridge.first_control_error.value,
                         bridge.first_control_error.length, bridge.first_control_error.result);
            }
            for (unsigned i = 0; i < atomic_load(&bridge.bulk_trace_count) && i < 4; ++i) {
                used_chars = strlen(result);
                snprintf(result + used_chars, sizeof(result) - used_chars,
                         "\nBeacon bulk %s endpoint %02x len %u: %d.",
                         bridge.bulk_trace[i].synchronous ? "sync" : "async",
                         bridge.bulk_trace[i].ep, bridge.bulk_trace[i].length, bridge.bulk_trace[i].result);
            }
            used_chars = strlen(result);
            snprintf(result + used_chars, sizeof(result) - used_chars,
                     "\nSYS_CFG1 before driver boot: %d (0x%08x); after boot: %d (0x%08x)."
                     "\nOptional descriptors skipped: %u. First physical controls:",
                     before_boot, before_value, after_boot, after_value, bridge.optional_descriptors_skipped);
            for (unsigned i = 0; i < bridge.trace_count; ++i) {
                used_chars = strlen(result);
                snprintf(result + used_chars, sizeof(result) - used_chars,
                         "\n%02x:%02x value %04x index %u len %u: %d", bridge.control_trace[i].type,
                         bridge.control_trace[i].request, bridge.control_trace[i].value,
                         bridge.control_trace[i].index, bridge.control_trace[i].length,
                         bridge.control_trace[i].result);
            }
        }
    }
    lkl_sys_close(pair[0]);
    lkl_sys_close(pair[1]);
    pthread_mutex_destroy(&bridge.llock);
    pthread_mutex_destroy(&bridge.wlock);
    leftover_transfers = bridge.pending;
    return (*env)->NewStringUTF(env, result);
}

static void release_scan_buffers(void)
{
    // Android has now closed the descriptor, which cancels outstanding URBs.
    while (leftover_transfers) {
        struct urb_pending *transfer = leftover_transfers;
        leftover_transfers = transfer->next;
        free(transfer->buffer);
        free(transfer);
    }
}

JNIEXPORT jstring JNICALL
Java_dev_dslink_usbprobe_ProbeActivity_scanRadio(JNIEnv *env, jobject activity,
                                                jint usb_fd, jbyteArray firmware,
                                                jbyteArray beacon, jboolean join)
{
    return run_radio(env, usb_fd, firmware, beacon, join, -1);
}

JNIEXPORT void JNICALL
Java_dev_dslink_usbprobe_ProbeActivity_releaseScanBuffers(JNIEnv *env, jobject activity)
{
    release_scan_buffers();
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_ui_emulator_UsbDsRadio_nativePrepare(JNIEnv *env, jobject instance)
{
    atomic_store(&live_stop, 0);
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_ui_emulator_UsbDsRadio_nativeStop(JNIEnv *env, jobject instance)
{
    atomic_store(&live_stop, 1);
}

JNIEXPORT jstring JNICALL
Java_me_magnum_melonds_ui_emulator_UsbDsRadio_nativeRun(JNIEnv *env, jobject instance,
                                                        jint usb_fd, jbyteArray firmware)
{
    int udp = live_udp_socket();
    if (udp < 0) {
        char error[100];
        snprintf(error, sizeof(error), "Could not open the local DS Link socket (%d).", udp);
        return (*env)->NewStringUTF(env, error);
    }
    jstring result = run_radio(env, usb_fd, firmware, NULL, 0, udp);
    close(udp);
    return result;
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_ui_emulator_UsbDsRadio_nativeRelease(JNIEnv *env, jobject instance)
{
    release_scan_buffers();
}

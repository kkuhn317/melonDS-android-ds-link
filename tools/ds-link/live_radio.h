// SPDX-License-Identifier: GPL-2.0
// The loopback protocol is shared with the verified Android melonDS build.
#include <netinet/in.h>
#include <stdbool.h>

enum {
    MP_SEND_PACKET = 1, MP_SEND_POLL, MP_SEND_ACK, MP_RECEIVE_MANAGEMENT,
    MP_RECEIVE_REPLY, MP_SEND_TIMED_POLL, MP_END_MARKER,
    MP_HEADER = 5, DS_HEADER = 12, MP_MAX_FRAME = 1024,
};

static const uint8_t poll_group[] = {3, 9, 0xbf, 0, 0, 0};
static const uint8_t ack_group[] = {3, 9, 0xbf, 0, 0, 3};
static const uint8_t reply_group[] = {3, 9, 0xbf, 0, 0, 0x10};
static const uint8_t radiotap_tx[] = {0, 0, 12, 0, 4, 128, 0, 0, 4, 0, 8, 0};
static atomic_bool live_stop;

struct live_packet {
    uint8_t data[MP_HEADER + MP_MAX_FRAME + 1];
    size_t size;
};

static unsigned le16(const uint8_t *data)
{
    return data[0] | ((unsigned)data[1] << 8);
}

static void put_le16(uint8_t *data, unsigned value)
{
    data[0] = value & 0xff;
    data[1] = (value >> 8) & 0xff;
}

static int live_udp_socket(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    struct sockaddr_in address = {
        .sin_family = AF_INET, .sin_port = htons(31987),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0) {
        address.sin_port = htons(31988);
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0)
            return fd;
    }
    int error = -errno;
    close(fd);
    return error;
}

static bool read_melon(int fd, struct live_packet *packet)
{
    ssize_t size = recv(fd, packet->data, sizeof(packet->data), MSG_DONTWAIT);
    if (size < 0)
        return false;
    packet->size = size;
    return true;
}

static bool valid_melon(const struct live_packet *packet)
{
    if (packet->size < MP_HEADER + DS_HEADER + 28 || packet->size > MP_HEADER + MP_MAX_FRAME)
        return false;
    return le16(packet->data + MP_HEADER + 10) == packet->size - MP_HEADER - DS_HEADER;
}

static size_t wait_live_beacon(int fd, uint8_t *beacon, uint8_t *channel)
{
    struct live_packet packet;
    // New Super Mario Bros. Mario vs. Luigi. Wait for its real emulator lobby.
    static const uint8_t game[] = {0x50, 0x01, 0x40, 0x00};
    while (!atomic_load(&live_stop)) {
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        if (poll(&ready, 1, 100) <= 0)
            continue;
        if (!read_melon(fd, &packet) || !valid_melon(&packet) || packet.data[0] != MP_SEND_PACKET)
            continue;
        const uint8_t *data = packet.data + MP_HEADER;
        const uint8_t *frame = data + DS_HEADER;
        size_t len = packet.size - MP_HEADER - DS_HEADER - 4;
        if (len < 36 || frame[0] != 0x80 || !data[9] ||
            memcmp(frame + 10, test_host, sizeof(test_host)) ||
            memcmp(frame + 16, test_host, sizeof(test_host)))
            continue;
        for (size_t pos = 36; pos + 2 <= len;) {
            size_t element = 2 + frame[pos + 1];
            if (pos + element > len)
                break;
            if (frame[pos] == 221 && element >= 20 &&
                memcmp(frame + pos + 2, "\x00\x09\xbf\x00", 4) == 0 &&
                memcmp(frame + pos + 14, game, sizeof(game)) == 0) {
                memcpy(beacon, frame, len);
                *channel = data[9];
                return len;
            }
            pos += element;
        }
    }
    return 0;
}

static bool tx_packet(int radio, const uint8_t *frame, size_t len)
{
    uint8_t packet[sizeof(radiotap_tx) + MP_MAX_FRAME];
    if (len > MP_MAX_FRAME)
        return false;
    memcpy(packet, radiotap_tx, sizeof(radiotap_tx));
    memcpy(packet + sizeof(radiotap_tx), frame, len);
    return lkl_sys_sendto(radio, packet, sizeof(radiotap_tx) + len, 0, NULL, 0)
        == (long)(sizeof(radiotap_tx) + len);
}

static bool deliver_to_melon(int udp, uint8_t kind, const uint8_t sequence[4],
                             uint8_t channel, const uint8_t *frame, size_t len,
                             bool has_fcs)
{
    const size_t ds_len = len + (has_fcs ? 0 : 4);
    if (ds_len + DS_HEADER > MP_MAX_FRAME)
        return false;
    uint8_t packet[MP_HEADER + MP_MAX_FRAME] = {0};
    packet[0] = kind;
    if (sequence)
        memcpy(packet + 1, sequence, 4);
    uint8_t *ds = packet + MP_HEADER;
    ds[8] = 20;
    ds[9] = channel;
    put_le16(ds + 10, ds_len);
    memcpy(ds + DS_HEADER, frame, len);
    const size_t packet_len = MP_HEADER + DS_HEADER + ds_len;
    return send(udp, packet, packet_len, MSG_DONTWAIT) == (ssize_t)packet_len;
}

static const uint8_t *unwrap_radio(const uint8_t *packet, size_t count,
                                   size_t *len, bool *has_fcs)
{
    if (count < 8 || packet[0] != 0)
        return NULL;
    size_t header = le16(packet + 2);
    if (header < 8 || header > count || count - header < 24)
        return NULL;
    const unsigned fields = packet[4];
    size_t flags_offset = 8;
    while (packet[flags_offset - 1] & 0x80) {
        flags_offset += 4;
        if (flags_offset > header)
            return NULL;
    }
    if (fields & 1)
        flags_offset = ((flags_offset + 7) & ~7u) + 8;
    unsigned flags = (fields & 2) && flags_offset < header ? packet[flags_offset] : 0;
    if (flags & 0x40)
        return NULL;
    *has_fcs = (flags & 0x10) != 0;
    *len = count - header;
    return packet + header;
}

struct live_state {
    struct join_result join;
    uint8_t channel;
    uint8_t poll_sequence[4];
    uint8_t local_ack_sequence[4];
    uint8_t ack_frame[28];
    bool have_auth_sequence, have_assoc_sequence, melon_authenticated;
    bool melon_associated, pending, timed, ack_sent;
    uint16_t auth_sequence, assoc_sequence;
    uint8_t queued_assoc[MP_MAX_FRAME - DS_HEADER - 4];
    size_t queued_assoc_length;
    unsigned polls, replies, game_replies, local_acks, tx_errors;
    uint64_t started_ms;
    unsigned trace_count;
    struct {
        unsigned ms;
        const char *event;
        unsigned sequence, detail;
    } trace[36];
};

static uint64_t live_millis(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static unsigned game_sequence(const uint8_t p[4])
{
    return p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static void trace_live(struct live_state *state, const char *event, unsigned sequence, unsigned detail)
{
    const unsigned slot = state->trace_count++ % 36;
    state->trace[slot].ms = live_millis() - state->started_ms;
    state->trace[slot].event = event;
    state->trace[slot].sequence = sequence;
    state->trace[slot].detail = detail;
}

static void apply_melon_packet(int radio, int udp, const struct live_packet *packet,
                               struct live_state *state)
{
    if (packet->size == MP_HEADER && packet->data[0] == MP_END_MARKER) {
        trace_live(state, "emulator MP_End", game_sequence(packet->data + 1), 0);
        return;
    }
    if (!valid_melon(packet))
        return;
    const uint8_t *data = packet->data + MP_HEADER;
    const uint8_t *frame = data + DS_HEADER;
    unsigned length = packet->size - MP_HEADER - DS_HEADER - 4;
    if (data[9] != state->channel || length < 24 ||
        memcmp(frame + 10, test_host, sizeof(test_host)) ||
        memcmp(frame + 16, test_host, sizeof(test_host)))
        return;

    unsigned kind = packet->data[0];
    if (kind == MP_SEND_PACKET) {
        if (length < 30 || memcmp(frame + 4, test_client, sizeof(test_client)))
            return;
        if (state->have_auth_sequence && frame[0] == 0xb0 &&
            memcmp(frame + 24, "\x00\x00\x02\x00\x00\x00", 6) == 0) {
            state->melon_authenticated = true;
            if (state->queued_assoc_length) {
                deliver_to_melon(udp, MP_RECEIVE_MANAGEMENT, NULL, state->channel,
                                 state->queued_assoc, state->queued_assoc_length, false);
                state->queued_assoc_length = 0;
            }
        } else if (state->melon_authenticated && state->have_assoc_sequence && frame[0] == 0x10 &&
                   le16(frame + 26) == 0 && (le16(frame + 28) & 0x3fff) == 1) {
            state->melon_associated = true;
        }
        return;
    }
    if (!state->join.associated)
        return;

    if ((kind == MP_SEND_POLL || kind == MP_SEND_TIMED_POLL) &&
        length >= 30 && frame[0] == 0x28 && memcmp(frame + 4, poll_group, sizeof(poll_group)) == 0) {
        memcpy(state->poll_sequence, packet->data + 1, 4);
        state->timed = kind == MP_SEND_TIMED_POLL && state->melon_associated &&
                       le16(frame + 26) == 2 && data[8] == 20;
        if (state->timed) {
            memset(state->ack_frame, 0, sizeof(state->ack_frame));
            state->ack_frame[0] = 0x18;
            state->ack_frame[1] = 0x02;
            memcpy(state->ack_frame + 4, ack_group, sizeof(ack_group));
            memcpy(state->ack_frame + 10, test_host, sizeof(test_host));
            memcpy(state->ack_frame + 16, test_host, sizeof(test_host));
            memcpy(state->ack_frame + 22, data + 2, 2);
            memcpy(state->ack_frame + 24, data, 2);
        }
        state->pending = tx_packet(radio, frame, length);
        trace_live(state, state->pending ? "poll queued" : "poll queue error",
                   game_sequence(state->poll_sequence), length);
        if (state->pending) {
            if (++state->polls == 1)
                __android_log_print(ANDROID_LOG_INFO, "DSLinkRadio", "Sent first melonDS poll");
        } else {
            ++state->tx_errors;
        }
    } else if (kind == MP_SEND_ACK && frame[0] == 0x18 &&
               memcmp(frame + 4, ack_group, sizeof(ack_group)) == 0) {
        if (state->ack_sent && memcmp(state->local_ack_sequence, packet->data + 1, 4) == 0)
            state->ack_sent = false;
        else if (!tx_packet(radio, frame, length))
            ++state->tx_errors;
        trace_live(state, "emulator ACK", game_sequence(packet->data + 1), length >= 28 ? le16(frame + 26) : 0);
    }
}

static void receive_live_reply(int radio, int udp, const uint8_t *frame, size_t len,
                               bool fcs, struct live_state *state)
{
    if (!state->pending)
        return;
    trace_live(state, "DSi reply", game_sequence(state->poll_sequence), len);
    if (state->timed && tx_packet(radio, state->ack_frame, sizeof(state->ack_frame))) {
        memcpy(state->local_ack_sequence, state->poll_sequence, 4);
        state->ack_sent = true;
        ++state->local_acks;
        trace_live(state, "local ACK queued", game_sequence(state->poll_sequence), 0);
    }
    if (deliver_to_melon(udp, MP_RECEIVE_REPLY, state->poll_sequence, state->channel, frame, len, fcs)) {
        if (++state->replies == 1)
            __android_log_print(ANDROID_LOG_INFO, "DSLinkRadio", "Relayed first DSi reply");
        if (len >= 80)
            ++state->game_replies;
    }
    state->pending = false;
}

struct live_receiver {
    int radio, udp;
    struct live_state *state;
    pthread_mutex_t lock;
    atomic_int error;
};

static void *live_receive_thread(void *argument)
{
    struct live_receiver *rx = argument;
    uint8_t buffer[4096];
    struct lkl_pollfd ready = {.fd = rx->radio, .events = LKL_POLLIN};
    while (!atomic_load(&live_stop)) {
        long status = lkl_sys_poll(&ready, 1, 20);
        if (!status || status == -LKL_EINTR)
            continue;
        if (status < 0 || !(ready.revents & LKL_POLLIN)) {
            atomic_store(&rx->error, status < 0 ? status : -LKL_EIO);
            break;
        }
        for (int batch = 0; batch < 32 && !atomic_load(&live_stop); ++batch) {
            long count = lkl_sys_recvfrom(rx->radio, buffer, sizeof(buffer), MSG_DONTWAIT, NULL, NULL);
            if (count == -LKL_EAGAIN || count == -LKL_EINTR)
                break;
            if (count <= 0) {
                atomic_store(&rx->error, count < 0 ? count : -LKL_EIO);
                return NULL;
            }
            size_t len;
            bool fcs;
            const uint8_t *frame = unwrap_radio(buffer, count, &len, &fcs);
            if (!frame || (frame[0] & 0x0c) != 0x08 ||
                memcmp(frame + 4, test_host, sizeof(test_host)) ||
                memcmp(frame + 10, test_client, sizeof(test_client)) ||
                memcmp(frame + 16, reply_group, sizeof(reply_group)))
                continue;
            pthread_mutex_lock(&rx->lock);
            receive_live_reply(rx->radio, rx->udp, frame, len, fcs, rx->state);
            pthread_mutex_unlock(&rx->lock);
        }
    }
    return NULL;
}

static void reset_live_join(int control, unsigned family, int index, struct live_state *state)
{
    if (state->join.station_added) {
        struct netlink_request request = request_for(family, NL80211_CMD_DEL_STATION);
        put_u32(&request, NL80211_ATTR_IFINDEX, index);
        put_attr(&request, NL80211_ATTR_MAC, test_client, sizeof(test_client));
        int rc = exchange(control, &request);
        if (rc < 0 && rc != -LKL_ENOENT)
            state->join.last_error = rc;
    }
    state->join.station_added = 0;
    state->join.authenticated = 0;
    state->join.associated = 0;
    state->have_auth_sequence = false;
    state->have_assoc_sequence = false;
    state->melon_authenticated = false;
    state->melon_associated = false;
    state->queued_assoc_length = 0;
    state->pending = false;
    state->ack_sent = false;
}

static void forward_join_frame(int control, unsigned family, int index, int udp,
                               const uint8_t *frame, size_t len, struct live_state *state)
{
    const unsigned sequence = le16(frame + 22);
    if (frame[0] == 0xc0 || frame[0] == 0xa0) {
        trace_live(state, "DSi left", sequence, le16(frame + 24));
        if (state->have_auth_sequence)
            deliver_to_melon(udp, MP_RECEIVE_MANAGEMENT, NULL, state->channel, frame, len, false);
        reset_live_join(control, family, index, state);
        return;
    }
    if (frame[0] == 0xb0 && len >= 30 &&
        memcmp(frame + 24, "\x00\x00\x01\x00\x00\x00", 6) == 0) {
        if (!state->have_auth_sequence || sequence != state->auth_sequence) {
            reset_live_join(control, family, index, state);
            state->have_auth_sequence = true;
            state->auth_sequence = sequence;
            deliver_to_melon(udp, MP_RECEIVE_MANAGEMENT, NULL, state->channel, frame, len, false);
        }
    } else if (frame[0] == 0 && len >= 28 && state->have_auth_sequence &&
               (!state->have_assoc_sequence || sequence != state->assoc_sequence)) {
        state->have_assoc_sequence = true;
        state->assoc_sequence = sequence;
        if (state->melon_authenticated) {
            deliver_to_melon(udp, MP_RECEIVE_MANAGEMENT, NULL, state->channel, frame, len, false);
        } else if (len <= sizeof(state->queued_assoc)) {
            memcpy(state->queued_assoc, frame, len);
            state->queued_assoc_length = len;
        }
    }
    handle_join_frame(control, family, index, frame, len, &state->join);
}

static void receive_live_management(int events, int control, unsigned family, int index,
                                    int udp, struct live_state *state)
{
    union { struct nlmsghdr align; uint8_t data[4096]; } reply;
    long count = lkl_sys_recvfrom(events, reply.data, sizeof(reply.data),
                                  MSG_DONTWAIT, NULL, NULL);
    if (count <= 0)
        return;
    int remaining = count;
    for (struct nlmsghdr *msg = &reply.align; NLMSG_OK(msg, remaining);
         msg = NLMSG_NEXT(msg, remaining)) {
        if (msg->nlmsg_type != family || msg->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN)
            continue;
        struct genlmsghdr *header = NLMSG_DATA(msg);
        if (header->cmd != NL80211_CMD_FRAME)
            continue;
        unsigned left = msg->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN;
        uint8_t *cursor = (uint8_t *)header + GENL_HDRLEN;
        while (left >= NLA_HDRLEN) {
            struct nlattr *attr = (struct nlattr *)cursor;
            if (attr->nla_len < NLA_HDRLEN || NLA_ALIGN(attr->nla_len) > left)
                break;
            if (attr->nla_type == NL80211_ATTR_FRAME && attr->nla_len >= NLA_HDRLEN + 26) {
                const uint8_t *frame = cursor + NLA_HDRLEN;
                size_t len = attr->nla_len - NLA_HDRLEN;
                if (memcmp(frame + 4, test_host, sizeof(test_host)) == 0 &&
                    memcmp(frame + 10, test_client, sizeof(test_client)) == 0 &&
                    memcmp(frame + 16, test_host, sizeof(test_host)) == 0) {
                    forward_join_frame(control, family, index, udp, frame, len, state);
                }
            }
            left -= NLA_ALIGN(attr->nla_len);
            cursor += NLA_ALIGN(attr->nla_len);
        }
    }
}

static int open_live_monitor(int control, unsigned family, int index)
{
    const char monitor[] = "dslinkmon0";
    // NEW_INTERFACE accepts IFINDEX as the reference to the AP's radio.
    struct netlink_request request = request_for(family, NL80211_CMD_NEW_INTERFACE);
    put_u32(&request, NL80211_ATTR_IFINDEX, index);
    put_u32(&request, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_MONITOR);
    put_attr(&request, NL80211_ATTR_IFNAME, monitor, sizeof(monitor));
    const struct nlattr flag = {.nla_len = NLA_HDRLEN, .nla_type = NL80211_MNTR_FLAG_OTHER_BSS};
    put_attr(&request, NL80211_ATTR_MNTR_FLAGS | NLA_F_NESTED, &flag, sizeof(flag));
    int rc = exchange(control, &request);
    if (rc < 0)
        return rc;
    return lkl_ifname_to_ifindex((char *)monitor);
}

static void run_live_radio(int events, int control, unsigned family, int ap,
                           int udp, uint8_t channel, char *result, size_t size)
{
    int monitor = open_live_monitor(control, family, ap);
    if (monitor <= 0) {
        snprintf(result, size, "Could not create the DS monitor interface (%d).", monitor);
        return;
    }
    int radio = -1;
    int rc = lkl_if_up(monitor);
    if (rc < 0) {
        snprintf(result, size, "Could not enable the DS monitor interface (%d).", rc);
        goto cleanup;
    }
    int protocol = htons(3); // ETH_P_ALL
    radio = lkl_sys_socket(LKL_AF_PACKET, LKL_SOCK_RAW, protocol);
    struct sockaddr_ll link = {.sll_family = AF_PACKET, .sll_protocol = protocol,
                               .sll_ifindex = monitor};
    rc = radio < 0 ? radio : lkl_sys_bind(radio, (struct lkl_sockaddr *)&link, sizeof(link));
    if (rc < 0) {
        snprintf(result, size, "Could not open the DS radio packet socket (%d).", rc);
        goto cleanup;
    }
    struct live_state state = {.channel = channel, .started_ms = live_millis()};
    struct live_receiver receiver = {.radio = radio, .udp = udp, .state = &state};
    atomic_init(&receiver.error, 0);
    if (pthread_mutex_init(&receiver.lock, NULL) != 0) {
        snprintf(result, size, "Could not create the DS reply lock.");
        goto cleanup;
    }
    pthread_t receive_thread;
    rc = pthread_create(&receive_thread, NULL, live_receive_thread, &receiver);
    if (rc != 0) {
        snprintf(result, size, "Could not start the DS reply thread (%d).", rc);
        pthread_mutex_destroy(&receiver.lock);
        goto cleanup;
    }
    __android_log_print(ANDROID_LOG_INFO, "DSLinkRadio", "Ready; phone hosts a DS lobby on channel 1");
    while (!atomic_load(&live_stop) && !atomic_load(&receiver.error)) {
        pthread_mutex_lock(&receiver.lock);
        receive_live_management(events, control, family, ap, udp, &state);
        pthread_mutex_unlock(&receiver.lock);
        struct live_packet packet;
        for (unsigned handled = 0; handled < 24 && read_melon(udp, &packet); ++handled) {
            pthread_mutex_lock(&receiver.lock);
            apply_melon_packet(radio, udp, &packet, &state);
            pthread_mutex_unlock(&receiver.lock);
        }

        struct pollfd ready = {.fd = udp, .events = POLLIN};
        struct timespec delay = {.tv_nsec = 500000};
        ppoll(&ready, 1, &delay, NULL);
    }
    pthread_join(receive_thread, NULL);
    pthread_mutex_destroy(&receiver.lock);
    snprintf(result, size, "USB DS Link: %u auth, %u assoc, %u polls, %u DSi replies (%u game), "
             "%u local ACKs, %u TX errors, last join error %d, RX error %d.", state.join.auth_replies,
             state.join.assoc_replies, state.polls, state.replies, state.game_replies,
             state.local_acks, state.tx_errors, state.join.last_error, atomic_load(&receiver.error));
    unsigned first = state.trace_count > 36 ? state.trace_count - 36 : 0;
    size_t used = strlen(result);
    for (unsigned i = first; i < state.trace_count && used + 1 < size; ++i) {
        unsigned slot = i % 36;
        int written = snprintf(result + used, size - used, "\n%u ms %s seq=%u detail=%u",
                               state.trace[slot].ms, state.trace[slot].event,
                               state.trace[slot].sequence, state.trace[slot].detail);
        if (written < 0 || (size_t)written >= size - used)
            break;
        used += written;
    }
cleanup:
    if (radio >= 0)
        lkl_sys_close(radio);
    lkl_if_down(monitor);
    struct netlink_request request = request_for(family, NL80211_CMD_DEL_INTERFACE);
    put_u32(&request, NL80211_ATTR_IFINDEX, monitor);
    exchange(control, &request);
}

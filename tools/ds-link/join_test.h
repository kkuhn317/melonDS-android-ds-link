// SPDX-License-Identifier: GPL-2.0
// Included by receiver.c after the nl80211 request helpers.

static const uint8_t test_host[] = {0x00, 0x09, 0xbf, 0x11, 0x22, 0x33};
static const uint8_t test_client[] = {0x78, 0xa2, 0xa0, 0xb8, 0x99, 0x37};
static const uint8_t ds_basic_rates[] = {0x82, 0x84};

struct join_result {
    unsigned auth_requests, auth_replies, assoc_requests, assoc_replies;
    int authenticated, associated;
    int station_added;
    int last_error;
};

static int register_join_events(int socket, unsigned family, int index, int departures)
{
    const uint16_t types[] = {0x00b0, 0x0000, 0x00c0, 0x00a0};
    for (unsigned i = 0; i < (departures ? 4u : 2u); ++i) {
        struct netlink_request request = request_for(family, NL80211_CMD_REGISTER_FRAME);
        put_u32(&request, NL80211_ATTR_IFINDEX, index);
        put_attr(&request, NL80211_ATTR_FRAME_TYPE, &types[i], sizeof(types[i]));
        put_attr(&request, NL80211_ATTR_FRAME_MATCH, "", 0);
        int rc = exchange(socket, &request);
        if (rc < 0)
            return rc;
    }
    return 0;
}

static void make_join_reply(uint8_t *response, unsigned subtype)
{
    response[0] = subtype;
    response[2] = 0xa2; // Duration 162 us, as in the working DSi capture.
    memcpy(response + 4, test_client, sizeof(test_client));
    memcpy(response + 10, test_host, sizeof(test_host));
    memcpy(response + 16, test_host, sizeof(test_host));
}

static int transmit_management(int socket, unsigned family, int index,
                               const uint8_t *frame, size_t length)
{
    struct netlink_request request = request_for(family, NL80211_CMD_FRAME);
    put_u32(&request, NL80211_ATTR_IFINDEX, index);
    put_u32(&request, NL80211_ATTR_WIPHY_FREQ, 2412);
    put_attr(&request, NL80211_ATTR_FRAME, frame, length);
    return exchange(socket, &request);
}

static int add_ds_station(int socket, unsigned family, int index, uint16_t listen_interval)
{
    struct netlink_request request = request_for(family, NL80211_CMD_NEW_STATION);
    const uint16_t aid = 1;
    const uint16_t cap = 0x21; // ESS and short preamble.
    const struct nl80211_sta_flag_update flags = {
        .mask = (1u << NL80211_STA_FLAG_AUTHENTICATED) |
                (1u << NL80211_STA_FLAG_ASSOCIATED) |
                (1u << NL80211_STA_FLAG_AUTHORIZED) |
                (1u << NL80211_STA_FLAG_SHORT_PREAMBLE),
        .set = (1u << NL80211_STA_FLAG_AUTHENTICATED) |
               (1u << NL80211_STA_FLAG_ASSOCIATED) |
               (1u << NL80211_STA_FLAG_AUTHORIZED) |
               (1u << NL80211_STA_FLAG_SHORT_PREAMBLE),
    };
    put_u32(&request, NL80211_ATTR_IFINDEX, index);
    put_attr(&request, NL80211_ATTR_MAC, test_client, sizeof(test_client));
    put_attr(&request, NL80211_ATTR_STA_AID, &aid, sizeof(aid));
    put_attr(&request, NL80211_ATTR_STA_LISTEN_INTERVAL, &listen_interval, sizeof(listen_interval));
    put_attr(&request, NL80211_ATTR_STA_CAPABILITY, &cap, sizeof(cap));
    put_attr(&request, NL80211_ATTR_STA_SUPPORTED_RATES, ds_basic_rates, sizeof(ds_basic_rates));
    put_attr(&request, NL80211_ATTR_STA_FLAGS2, &flags, sizeof(flags));
    return exchange(socket, &request);
}

static void handle_join_frame(int socket, unsigned family, int index,
                              const uint8_t *frame, size_t length,
                              struct join_result *state)
{
    if (length < 28 || memcmp(frame + 4, test_host, sizeof(test_host)) ||
        memcmp(frame + 10, test_client, sizeof(test_client)) ||
        memcmp(frame + 16, test_host, sizeof(test_host)))
        return;
    if (frame[0] == 0xb0 && length >= 30 &&
        memcmp(frame + 24, "\x00\x00\x01\x00\x00\x00", 6) == 0) {
        ++state->auth_requests;
        uint8_t response[30] = {0};
        make_join_reply(response, 0xb0);
        response[26] = 2;
        int rc = transmit_management(socket, family, index, response, sizeof(response));
        if (rc < 0)
            state->last_error = rc;
        else {
            ++state->auth_replies;
            state->authenticated = 1;
        }
    } else if (frame[0] == 0x00) {
        ++state->assoc_requests;
        if (!state->authenticated)
            return;
        if (!state->station_added) {
            uint16_t listen_interval = frame[26] | ((unsigned)frame[27] << 8);
            int rc = add_ds_station(socket, family, index, listen_interval ? listen_interval : 1);
            if (rc < 0) {
                state->last_error = rc;
                return;
            }
            state->station_added = 1;
        }
        uint8_t response[34] = {0};
        make_join_reply(response, 0x10);
        response[24] = 0x21;
        response[28] = 1;
        response[29] = 0xc0;
        response[30] = 1; // Supported rates element.
        response[31] = sizeof(ds_basic_rates);
        memcpy(response + 32, ds_basic_rates, sizeof(ds_basic_rates));
        int rc = transmit_management(socket, family, index, response, sizeof(response));
        if (rc < 0)
            state->last_error = rc;
        else {
            ++state->assoc_replies;
            state->associated = 1;
        }
    }
}

static void test_join(int events, int control, unsigned family, int index,
                      char *result, size_t size)
{
    union { struct nlmsghdr align; uint8_t data[4096]; } reply;
    struct join_result state = {0};
    struct timespec started, now;
    clock_gettime(CLOCK_MONOTONIC, &started);
    do {
        long count = lkl_sys_recvfrom(events, reply.data, sizeof(reply.data),
                                      MSG_DONTWAIT, NULL, NULL);
        if (count == -LKL_EAGAIN) {
            usleep(1000);
        } else if (count < 0) {
            state.last_error = count;
            break;
        } else {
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
                    if (attr->nla_type == NL80211_ATTR_FRAME)
                        handle_join_frame(control, family, index, cursor + NLA_HDRLEN,
                                          attr->nla_len - NLA_HDRLEN, &state);
                    left -= NLA_ALIGN(attr->nla_len);
                    cursor += NLA_ALIGN(attr->nla_len);
                }
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - started.tv_sec < 35);
    snprintf(result, size, "Join test finished.\nAuthentication: %u requests, %u replies submitted.\n"
             "Association: %u requests, %u replies submitted.\nAID 1: %s. Last driver error: %d.",
             state.auth_requests, state.auth_replies, state.assoc_requests, state.assoc_replies,
             state.station_added ? "assigned" : "unassigned", state.last_error);
}

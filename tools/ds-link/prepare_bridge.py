from pathlib import Path
import sys


source = Path(sys.argv[1]).read_text()
source = source[:source.index("/* mount tmpfs at /lib/firmware")]
source = source.replace("#include <errno.h>", "#include <errno.h>\n#include <stdatomic.h>")
source = source.replace("#include <lkl_host.h>", '#include <lkl_host.h>\n#include "usb_descriptor_cache.h"')
source = source.replace("uint8_t dir_in;", "uint8_t dir_in;\n\tint cancelled;\n\tint test_beacon;\n\tint ds_game;")
source = source.replace(
    "struct urb_pending *pending;",
    "struct urb_pending *pending;\n\tatomic_bool stopping;\n"
    "\tatomic_uint beacon_usb_ok, beacon_usb_error;\n"
    "\tuint8_t descriptors[4096];\n\tsize_t descriptor_length;\n"
    "\tatomic_uint cached_descriptors, reused_config, sync_control_ok, sync_control_errors;\n"
    "\tunsigned optional_descriptors_skipped, trace_count;\n"
    "\tatomic_uint bulk_trace_count;\n"
    "\tatomic_uint game_usb_ok, game_usb_error;\n"
    "\tatomic_int last_game_usb_error;\n"
    "\tstruct { unsigned ep, length, synchronous; int result; } bulk_trace[4];\n"
    "\tuint16_t out_packet_size[16];\n"
    "\tstruct { uint8_t type, request; uint16_t value, length; int result; unsigned after_ok; } first_control_error;\n"
    "\tstruct { uint8_t type, request; uint16_t value, index, length; int result; } control_trace[12];",
)

source = source.replace(
    "/* ---- RX: socket -> SUBMITURB ---- */",
    """struct control_request {
	uint8_t request_type, request;
	uint16_t value, index, length;
	uint32_t timeout;
	void *data;
};

static void trace_beacon_bulk(struct bridge *b, const struct urb_pending *p,
			      unsigned synchronous, int result)
{
	unsigned i = atomic_fetch_add(&b->bulk_trace_count, 1);
	if (i < 4) {
		b->bulk_trace[i].ep = p->urb.endpoint;
		b->bulk_trace[i].length = p->urb.buffer_length;
		b->bulk_trace[i].synchronous = synchronous;
		b->bulk_trace[i].result = result;
	}
}

static int t3u_control(struct bridge *b, const uint8_t setup[8], struct urb_pending *p)
{
	const size_t capacity = p->buffer_capacity - 8;
	uint8_t *payload = p->buffer + 8;
	size_t cached = t3u_cached_descriptor(b->descriptors, b->descriptor_length,
					     setup, payload, capacity);
	int count;
	if (cached) {
		atomic_fetch_add(&b->cached_descriptors, 1);
		count = cached;
	} else if (is_current_t3u_configuration(b->descriptors, b->descriptor_length, setup)) {
		atomic_fetch_add(&b->reused_config, 1);
		count = 0;
	} else if (setup[0] == 0x80 && setup[1] == 6 && (setup[3] == 3 || setup[3] == 15)) {
		// Android owns physical enumeration. The virtual device can proceed
		// without duplicate string and BOS requests to the physical T3U.
		++b->optional_descriptors_skipped;
		count = -EPIPE;
	} else {
		struct control_request transfer = {
			.request_type = setup[0], .request = setup[1],
			.value = setup[2] | ((uint16_t)setup[3] << 8),
			.index = setup[4] | ((uint16_t)setup[5] << 8),
			.length = setup[6] | ((uint16_t)setup[7] << 8),
			.timeout = 1000, .data = payload,
		};
		if (transfer.length > capacity) {
			count = -EINVAL;
		} else {
			count = ioctl(b->usbfs, _IOWR('U', 0, struct control_request), &transfer);
			if (count < 0)
				count = -errno;
		}
		if (count < 0) {
			if (atomic_fetch_add(&b->sync_control_errors, 1) == 0) {
				b->first_control_error.type = transfer.request_type;
				b->first_control_error.request = transfer.request;
				b->first_control_error.value = transfer.value;
				b->first_control_error.length = transfer.length;
				b->first_control_error.result = count;
				b->first_control_error.after_ok = atomic_load(&b->sync_control_ok);
			}
		} else
			atomic_fetch_add(&b->sync_control_ok, 1);
		if (b->trace_count < 12) {
			unsigned i = b->trace_count++;
			b->control_trace[i].type = transfer.request_type;
			b->control_trace[i].request = transfer.request;
			b->control_trace[i].value = transfer.value;
			b->control_trace[i].index = transfer.index;
			b->control_trace[i].length = transfer.length;
			b->control_trace[i].result = count;
		}
	}
	p->urb.actual_length = count < 0 ? 0 : count;
	p->urb.status = count < 0 ? count : 0;
	int rc = send_ret(b, p);
	free(p->buffer);
	free(p);
	return rc;
}

/* ---- RX: socket -> SUBMITURB ---- */""",
)

# DISCARDURB schedules a completion. Keep its backing storage until reap.
start = source.index("\t\t\tstruct cmd_submit cs; sock_rd(b, &cs, sizeof(cs));")
end = source.index("\n\t\t\tuint8_t buf[sizeof(rh)", start)
source = source[:start] + """			struct cmd_submit cs;
			if (sock_rd(b, &cs, sizeof(cs))) break;
			uint32_t target;
			memcpy(&target, cs.setup, sizeof(target));
			target = be32(target);
			int status = 0;
			pthread_mutex_lock(&b->llock);
			for (struct urb_pending *p = b->pending; p; p = p->next) {
				if (p->seqnum == target) {
					if (ioctl(b->usbfs, USBDEVFS_DISCARDURB, &p->urb) == 0) {
						p->cancelled = 1;
						status = -ECONNRESET;
					}
					break;
				}
			}
			pthread_mutex_unlock(&b->llock);
			struct hdr_basic rh = { be32(USBIP_RET_UNLINK), hb.seqnum, hb.devid, hb.direction, hb.ep };
			struct ret_submit rs = { .status = be32((uint32_t)status) };""" + source[end:]
source = source.replace(
    "for (;;) {\n\t\tstruct pollfd pfd",
    "while (!atomic_load(&b->stopping)) {\n\t\tstruct pollfd pfd",
)
source = source.replace(
    "if (!(pfd.revents & (POLLOUT | POLLERR | POLLHUP))) continue;",
    "if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;\n"
    "\t\tif (!(pfd.revents & POLLOUT)) continue;",
)
source = source.replace(
    "list_take(b, p->seqnum);\n\t\t\tsend_ret(b, p);",
    "list_take(b, p->seqnum);\n"
    "\t\t\tif (p->test_beacon) {\n"
    "\t\t\t\tif (p->urb.status == 0) atomic_fetch_add(&b->beacon_usb_ok, 1);\n"
    "\t\t\t\telse atomic_fetch_add(&b->beacon_usb_error, 1);\n"
    "\t\t\t\ttrace_beacon_bulk(b, p, 0, p->urb.status ? p->urb.status : p->urb.actual_length);\n"
    "\t\t\t}\n\t\t\tif (!p->cancelled) send_ret(b, p);",
)
source = source.replace(
    "uint8_t *full = malloc(8 + (size_t)buflen);",
    "uint8_t *full = malloc(8 + (size_t)buflen);\n\t\tif (!full) { free(p); return -1; }",
)
source = source.replace(
    "if (buflen > 0) p->buffer = malloc(buflen);",
    "if (buflen > 0) {\n\t\t\tp->buffer = malloc(buflen);\n"
    "\t\t\tif (!p->buffer) { free(p); return -1; }\n\t\t}",
)
source = source.replace(
    "\tlist_push(b, p);",
    """	if (type == USBDEVFS_URB_TYPE_CONTROL &&
	    is_t3u_descriptor(b->descriptors, b->descriptor_length))
		return t3u_control(b, cs.setup, p);

	// Match the broadcast destination followed by our source and BSSID.
	static const uint8_t beacon_addresses[] = {
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0x00, 0x09, 0xbf, 0x11, 0x22, 0x33,
		0x00, 0x09, 0xbf, 0x11, 0x22, 0x33,
	};
	if (type == USBDEVFS_URB_TYPE_BULK && !p->dir_in &&
	    buflen >= (int)sizeof(beacon_addresses)) {
		const uint8_t *address = memmem(p->buffer, buflen, beacon_addresses, sizeof(beacon_addresses));
		p->test_beacon = address && address >= p->buffer + 4 && address[-4] == 0x80;
		static const uint8_t poll_addresses[] = {
			3, 9, 0xbf, 0, 0, 0, 0, 9, 0xbf, 0x11, 0x22, 0x33, 0, 9, 0xbf, 0x11, 0x22, 0x33
		};
		static const uint8_t ack_addresses[] = {
			3, 9, 0xbf, 0, 0, 3, 0, 9, 0xbf, 0x11, 0x22, 0x33, 0, 9, 0xbf, 0x11, 0x22, 0x33
		};
		address = memmem(p->buffer, buflen, poll_addresses, sizeof(poll_addresses));
		p->ds_game = address && address >= p->buffer + 4 && address[-4] == 0x28;
		if (!p->ds_game) {
			address = memmem(p->buffer, buflen, ack_addresses, sizeof(ack_addresses));
			p->ds_game = address && address >= p->buffer + 4 && address[-4] == 0x18;
		}
	}

	unsigned max_packet = b->out_packet_size[ep_idx];
	int needs_zlp = (p->urb.flags & USBDEVFS_URB_ZERO_PACKET) &&
			(!max_packet || buflen % max_packet == 0);
	if ((p->test_beacon || p->ds_game) &&
	    is_t3u_descriptor(b->descriptors, b->descriptor_length) && !needs_zlp) {
		// Preserve the transfer framing and use a short bound for game frames.
		struct bulk_request {
			unsigned ep, length, timeout;
			void *data;
		} transfer = { .ep = p->urb.endpoint, .length = buflen, .timeout = p->ds_game ? 25 : 1000,
			       .data = p->buffer };
		int count = ioctl(b->usbfs, _IOWR('U', 2, struct bulk_request), &transfer);
		if (count < 0)
			count = -errno;
		p->urb.actual_length = count < 0 ? 0 : count;
		p->urb.status = count < 0 ? count : (count == buflen ? 0 : -EIO);
		if (p->test_beacon) {
			trace_beacon_bulk(b, p, 1, count);
			if (p->urb.status == 0) atomic_fetch_add(&b->beacon_usb_ok, 1);
			else atomic_fetch_add(&b->beacon_usb_error, 1);
		}
		if (p->ds_game) {
			if (p->urb.status == 0) atomic_fetch_add(&b->game_usb_ok, 1);
			else {
				atomic_fetch_add(&b->game_usb_error, 1);
				atomic_store(&b->last_game_usb_error, p->urb.status);
			}
		}
		int rc = send_ret(b, p);
		free(p->buffer);
		free(p);
		return rc;
	}

	list_push(b, p);""",
)
source = source.replace(
    "int e = errno;\n\t\tlist_take(b, seqnum);",
    "int e = errno;\n\t\tif (p->test_beacon) {\n"
    "\t\t\tatomic_fetch_add(&b->beacon_usb_error, 1);\n"
    "\t\t\ttrace_beacon_bulk(b, p, 0, -e);\n\t\t}\n"
    "\t\tlist_take(b, seqnum);",
)
old_cache = """	uint8_t raw[4096];
	lseek(b->usbfs, 0, SEEK_SET);
	int len = read(b->usbfs, raw, sizeof(raw));"""
new_cache = """	uint8_t *raw = b->descriptors;
	lseek(b->usbfs, 0, SEEK_SET);
	int len = read(b->usbfs, raw, sizeof(b->descriptors));
	b->descriptor_length = len > 0 ? len : 0;"""
if source.count(old_cache) != 1:
    raise SystemExit("Unexpected USB descriptor reader in the pinned bridge")
source = source.replace(old_cache, new_cache)
old_endpoint = "\t\t\tb->ep_type[(addr & 0x0F) | ((addr & 0x80) ? 0x10 : 0)] = t;"
if source.count(old_endpoint) != 1:
    raise SystemExit("Unexpected endpoint descriptor parser in the pinned bridge")
source = source.replace(old_endpoint, old_endpoint + """
			if (!(addr & 0x80) && attr == 2)
				b->out_packet_size[addr & 0x0f] =
					(raw[off + 4] | (raw[off + 5] << 8)) & 0x7ff;""")
Path(sys.argv[2]).write_text(source)

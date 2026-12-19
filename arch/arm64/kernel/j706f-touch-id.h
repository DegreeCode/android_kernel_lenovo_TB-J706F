/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_TOUCH_ID_H
#define J706F_TOUCH_ID_H

#include <linux/string.h>

/* Fixed GT7386 identity operation. No caller-selected address or payload. */
#define J706F_TOUCH_ADDR		0x5d
#define J706F_TOUCH_VERSION	0x8240
#define J706F_TOUCH_BYTES	12
#define J706F_TOUCH_LIMIT_US	100000U

enum j706f_touch_guard {
	J706F_TOUCH_WIRING	= 1U << 0,
	J706F_TOUCH_POWER	= 1U << 1,
	J706F_TOUCH_PADS	= 1U << 2,
	J706F_TOUCH_CLOCKS	= 1U << 3,
	J706F_TOUCH_I2C		= 1U << 4,
	J706F_TOUCH_FIFO	= 1U << 5,
	J706F_TOUCH_IDLE	= 1U << 6,
	J706F_TOUCH_READY	= (1U << 7) - 1,
};

enum j706f_touch_result {
	J706F_TOUCH_OK,
	J706F_TOUCH_INVALID,
	J706F_TOUCH_UNAVAILABLE,
	J706F_TOUCH_TIMEOUT,
	J706F_TOUCH_TRANSPORT,
	J706F_TOUCH_BAD_ID,
	J706F_TOUCH_UNSTABLE,
	J706F_TOUCH_RELEASE_FAILED,
};

struct j706f_touch_packet {
	unsigned char bytes[J706F_TOUCH_BYTES];
	unsigned int received;
};

/*
 * The caller serializes ownership for the entire operation. Each callback
 * must enforce J706F_TOUCH_LIMIT_US itself and return its monotonic elapsed
 * time. A missing or late measurement fails closed. No internal retries.
 *
 * status returns the exact live guard mask before each transfer. It must
 * never start a transaction or enable an unavailable resource.
 * read_version sends only the big-endian version pointer followed by a
 * repeated START and 12-byte read. Return the completed message count and
 * report the exact received length. Never retain the packet pointer.
 * release runs once for a valid invocation, including a failed first guard.
 * With zero attempts it must issue no I/O. Otherwise check final idle and
 * restore only owned state. Return zero only on confirmed cleanup.
 */
struct j706f_touch_ops {
	int (*status)(void *ctx, unsigned int *elapsed_us);
	int (*read_version)(void *ctx, struct j706f_touch_packet *packet,
			    unsigned int *elapsed_us);
	int (*release)(void *ctx, unsigned int attempts, unsigned int *elapsed_us);
};

static inline int j706f_touch_valid(const unsigned char *bytes, unsigned int size)
{
	unsigned int i, sum = 0;

	if (!bytes || size != J706F_TOUCH_BYTES)
		return 0;
	for (i = 0; i < size; i++)
		sum += bytes[i];
	return !(sum & 0xff) && bytes[0] == '7' && bytes[1] == '3' &&
		bytes[2] == '8' && bytes[3] == '6';
}

static inline enum j706f_touch_result
j706f_touch_identify(const struct j706f_touch_ops *ops, void *ctx)
{
	struct j706f_touch_packet samples[2] = {};
	enum j706f_touch_result result = J706F_TOUCH_OK;
	unsigned int elapsed, attempts = 0, i;
	int ret;

	if (!ctx || !ops || !ops->status || !ops->read_version || !ops->release)
		return J706F_TOUCH_INVALID;

	while (attempts < 2) {
		struct j706f_touch_packet *packet = &samples[attempts];

		elapsed = J706F_TOUCH_LIMIT_US;
		ret = ops->status(ctx, &elapsed);
		if (elapsed >= J706F_TOUCH_LIMIT_US) {
			result = J706F_TOUCH_TIMEOUT;
			break;
		}
		if (ret != J706F_TOUCH_READY) {
			result = J706F_TOUCH_UNAVAILABLE;
			break;
		}
		attempts++;
		elapsed = J706F_TOUCH_LIMIT_US;
		ret = ops->read_version(ctx, packet, &elapsed);
		if (elapsed >= J706F_TOUCH_LIMIT_US) {
			result = J706F_TOUCH_TIMEOUT;
			break;
		}
		if (ret != 2 || packet->received != J706F_TOUCH_BYTES) {
			result = J706F_TOUCH_TRANSPORT;
			break;
		}
		if (!j706f_touch_valid(packet->bytes, packet->received)) {
			result = J706F_TOUCH_BAD_ID;
			break;
		}
	}
	if (result == J706F_TOUCH_OK)
		for (i = 0; i < J706F_TOUCH_BYTES; i++)
			if (samples[0].bytes[i] != samples[1].bytes[i])
				result = J706F_TOUCH_UNSTABLE;

	memzero_explicit(samples, sizeof(samples));
	elapsed = J706F_TOUCH_LIMIT_US;
	if (ops->release(ctx, attempts, &elapsed) || elapsed >= J706F_TOUCH_LIMIT_US)
		return J706F_TOUCH_RELEASE_FAILED;
	return result;
}

#endif /* J706F_TOUCH_ID_H */

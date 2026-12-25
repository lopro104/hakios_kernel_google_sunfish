/*
 * The little of DER that Apple's key store and credential manager speak, apart from the kernel, so that the host tests it
 * (workbench/credential_test.c, refkey_test.c): a dictionary is a SET of SEQUENCEs of a name (UTF8String) and a value.
 * Reading takes no byte on trust: a length that does not fit, or is written longer than it needs to be, ends it.
 */
#ifndef HAKIOS_DER_CORE_H
#define HAKIOS_DER_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define DER_BOOLEAN     0x01
#define DER_INTEGER     0x02
#define DER_OCTETS      0x04
#define DER_TEXT        0x0c
#define DER_SEQUENCE    0x30
#define DER_SET         0x31

/* a piece of somebody else's bytes; none: no bytes at all */
struct der {
	const uint8_t *bytes;
	size_t length;
};

/* The element at the start of from, taken off it: its tag, what is in it, and the whole of it. */
static inline bool
der_next(struct der *from, uint8_t *tag, struct der *inside, struct der *whole)
{
	size_t head = 2, length;

	if (from->length < 2) {
		return false;
	}
	*tag = from->bytes[0];
	length = from->bytes[1];
	if (length >= 0x80) {
		size_t more = length & 0x7f;

		if (more == 0 || more > 3 || from->length < 2 + more || from->bytes[2] == 0) {
			return false;
		}
		length = 0;
		for (size_t i = 0; i < more; i++) {
			length = length << 8 | from->bytes[2 + i];
		}
		if (length < 0x80) {
			return false;
		}
		head += more;
	}
	if (length > from->length - head) {
		return false;
	}
	inside->bytes = from->bytes + head;
	inside->length = length;
	whole->bytes = from->bytes;
	whole->length = head + length;
	from->bytes += head + length;
	from->length -= head + length;
	return true;
}

/* one element, of this tag, and nothing after it */
static inline bool
der_only(struct der element, uint8_t tag, struct der *inside)
{
	struct der whole;
	uint8_t found;

	return der_next(&element, &found, inside, &whole) && found == tag && element.length == 0;
}

static inline bool
der_is(struct der text, const char *name)
{
	return text.length == strlen(name) && memcmp(text.bytes, name, text.length) == 0;
}

/* The next name and value of what is in a dictionary; false at its end, and with *broken when it is none. */
static inline bool
der_entry(struct der *from, struct der *name, struct der *value, bool *broken)
{
	struct der entry, whole;
	uint8_t tag;

	if (from->length == 0) {
		return false;
	}
	if (der_next(from, &tag, &entry, &whole) && tag == DER_SEQUENCE && der_next(&entry, &tag, name, &whole) &&
	    tag == DER_TEXT) {
		struct der inside;

		if (der_next(&entry, &tag, &inside, value) && entry.length == 0) {
			return true;
		}
	}
	*broken = true;
	return false;
}

/* The value (the whole element) of a name; false when there is none, or it is there twice, or this is no dictionary. */
static inline bool
der_find(struct der dictionary, const char *name, struct der *value)
{
	struct der from, key, at;
	bool broken = false, found = false;

	if (!der_only(dictionary, DER_SET, &from)) {
		return false;
	}
	while (der_entry(&from, &key, &at, &broken)) {
		if (der_is(key, name)) {
			if (found) {
				return false;
			}
			found = true;
			*value = at;
		}
	}
	return found && !broken;
}

static inline bool
der_bool(struct der element, bool *value)
{
	struct der inside;

	if (!der_only(element, DER_BOOLEAN, &inside) || inside.length != 1) {
		return false;
	}
	*value = inside.bytes[0] != 0;
	return true;
}

/* a number that is not negative and has 31 bits at most */
static inline bool
der_number(struct der element, uint32_t *value)
{
	struct der inside;

	if (!der_only(element, DER_INTEGER, &inside) || inside.length == 0 || inside.length > 4 || inside.bytes[0] >= 0x80) {
		return false;
	}
	*value = 0;
	for (size_t i = 0; i < inside.length; i++) {
		*value = *value << 8 | inside.bytes[i];
	}
	return true;
}

/* Writing goes from the end of a buffer to its start, as every length is known then. */
struct der_out {
	uint8_t *bytes;
	size_t at;                      /* what is written starts here */
	bool full;
};

static inline void
der_put(struct der_out *out, const void *bytes, size_t length)
{
	if (out->full || length > out->at) {
		out->full = true;
		return;
	}
	out->at -= length;
	if (length > 0) {
		memcpy(out->bytes + out->at, bytes, length);
	}
}

/* the head for the length bytes written last */
static inline void
der_put_head(struct der_out *out, uint8_t tag, size_t length)
{
	uint8_t head[6];
	size_t at = sizeof(head);

	if (length < 0x80) {
		head[--at] = (uint8_t)length;
	} else {
		size_t left = length;
		uint8_t more = 0x80;

		for (; left != 0; left >>= 8, more++) {
			head[--at] = (uint8_t)left;
		}
		head[--at] = more;
	}
	head[--at] = tag;
	der_put(out, head + at, sizeof(head) - at);
}

/* The name of the value written since end, and with it a dictionary's entry. */
static inline void
der_put_name(struct der_out *out, const char *name, size_t end)
{
	der_put(out, name, strlen(name));
	der_put_head(out, DER_TEXT, strlen(name));
	der_put_head(out, DER_SEQUENCE, end - out->at);
}

static inline void
der_put_number(struct der_out *out, const char *name, uint32_t value)
{
	size_t end = out->at, length = 0;

	do {
		uint8_t byte = (uint8_t)value;

		der_put(out, &byte, 1);
		value >>= 8;
		length++;
		if (value == 0 && byte >= 0x80) {
			byte = 0;
			der_put(out, &byte, 1);
			length++;
		}
	} while (value != 0);
	der_put_head(out, DER_INTEGER, length);
	der_put_name(out, name, end);
}

#endif /* HAKIOS_DER_CORE_H */

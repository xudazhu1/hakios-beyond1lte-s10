/* 3GPP TS 23.038 alphabet and TS 23.040 SMS-SUBMIT/SMS-DELIVER TPDU codec. */
#include "sms_pdu.h"
#include <stdio.h>
#include <string.h>

static const uint16_t gsm_basic[128] = {
	'@', 0x00a3, '$', 0x00a5, 0x00e8, 0x00e9, 0x00f9, 0x00ec, 0x00f2, 0x00c7, '\n', 0x00d8,
	0x00f8, '\r', 0x00c5, 0x00e5, 0x0394, '_', 0x03a6, 0x0393, 0x039b, 0x03a9, 0x03a0,
	0x03a8, 0x03a3, 0x0398, 0x039e, 0xffff, 0x00c6, 0x00e6, 0x00df, 0x00c9,
	' ', '!', '"', '#', 0x00a4, '%', '&', '\'', '(', ')', '*', '+', ',', '-', '.', '/',
	'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', ':', ';', '<', '=', '>', '?',
	0x00a1, 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',
	'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 0x00c4, 0x00d6, 0x00d1,
	0x00dc, 0x00a7, 0x00bf, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l',
	'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z', 0x00e4,
	0x00f6, 0x00f1, 0x00fc, 0x00e0
};

static const struct {
	uint16_t unicode;
	uint8_t code;
} gsm_ext[] = {
	{ 0x000c, 0x0a }, { '^', 0x14 }, { '{', 0x28 }, { '}', 0x29 }, { '\\', 0x2f },
	{ '[', 0x3c }, { '~', 0x3d }, { ']', 0x3e }, { '|', 0x40 }, { 0x20ac, 0x65 }
};

static bool
next_utf8(const uint8_t **pp, const uint8_t *end, uint32_t *cp)
{
	const uint8_t *p = *pp;
	uint8_t c = *p++;
	uint32_t v;
	unsigned n, min;

	if (c < 0x80) {
		*pp = p;
		*cp = c;
		return c != 0;
	}
	if (c >= 0xc2 && c <= 0xdf) {
		n = 1;
		v = c & 31u;
		min = 0x80;
	} else if (c >= 0xe0 && c <= 0xef) {
		n = 2;
		v = c & 15u;
		min = 0x800;
	} else if (c >= 0xf0 && c <= 0xf4) {
		n = 3;
		v = c & 7u;
		min = 0x10000;
	} else {
		return false;
	}
	if ((size_t)(end - p) < n) {
		return false;
	}
	for (unsigned i = 0; i < n; i++) {
		c = *p++;
		if ((c & 0xc0) != 0x80) {
			return false;
		}
		v = (v << 6) | (c & 63u);
	}
	if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) {
		return false;
	}
	*pp = p;
	*cp = v;
	return true;
}

static bool
emit_utf8(char *out, size_t cap, size_t *used, uint16_t c)
{
	size_t n;

	if (c == 0 || c == 0xffff || (c >= 0xd800 && c <= 0xdfff)) {
		return false;
	}
	n = c < 0x80 ? 1 : c < 0x800 ? 2 : 3;
	if (*used + n + 1 > cap) {
		return false;
	}
	if (n == 1) {
		out[(*used)++] = (char)c;
	} else if (n == 2) {
		out[(*used)++] = (char)(0xc0 | (c >> 6));
		out[(*used)++] = (char)(0x80 | (c & 63));
	} else {
		out[(*used)++] = (char)(0xe0 | (c >> 12));
		out[(*used)++] = (char)(0x80 | ((c >> 6) & 63));
		out[(*used)++] = (char)(0x80 | (c & 63));
	}
	out[*used] = 0;
	return true;
}

static unsigned
gsm_code(uint32_t c, uint8_t code[2])
{
	for (unsigned i = 0; i < 128; i++) {
		if (i != 27 && gsm_basic[i] == c) {
			code[0] = (uint8_t)i;
			return 1;
		}
	}
	for (size_t i = 0; i < sizeof(gsm_ext) / sizeof(gsm_ext[0]); i++) {
		if (gsm_ext[i].unicode == c) {
			code[0] = 27;
			code[1] = gsm_ext[i].code;
			return 2;
		}
	}
	return 0;
}

static void
set_septet(uint8_t *data, size_t bit, uint8_t code)
{
	for (unsigned i = 0; i < 7; i++) {
		if (code & (1u << i)) {
			data[(bit + i) / 8] |= (uint8_t)(1u << ((bit + i) % 8));
		}
	}
}

static uint8_t
get_septet(const uint8_t *data, size_t bit)
{
	uint8_t v = 0;

	for (unsigned i = 0; i < 7; i++) {
		if (data[(bit + i) / 8] & (1u << ((bit + i) % 8))) {
			v |= (uint8_t)(1u << i);
		}
	}
	return v;
}

static bool
gsm_decode(const uint8_t *p, size_t bit, size_t count, char *text, size_t cap)
{
	size_t used = 0;
	bool esc = false;

	text[0] = 0;
	for (size_t i = 0; i < count; i++, bit += 7) {
		uint8_t v = get_septet(p, bit);
		uint16_t c = 0xffff;

		if (esc) {
			for (size_t j = 0; j < sizeof(gsm_ext) / sizeof(gsm_ext[0]); j++) {
				if (gsm_ext[j].code == v) {
					c = gsm_ext[j].unicode;
				}
			}
			esc = false;
		} else if (v == 27) {
			esc = true;
			continue;
		} else {
			c = gsm_basic[v];
		}
		if (!emit_utf8(text, cap, &used, c)) {
			return false;
		}
	}
	return !esc;
}

bool
sms_encode_utf8(const char *to, const char *text, uint8_t first_mr, uint8_t concat_ref,
    struct sms_encoded *out)
{
	uint32_t cps[1024];
	size_t nc = 0, nbytes, nd;
	bool intl, gsm = true;
	const char *digits;
	const uint8_t *p, *end;
	size_t units = 0, capacity, first = 0;

	if (to == NULL || text == NULL || out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	intl = to[0] == '+';
	digits = to + (intl ? 1 : 0);
	nd = strlen(digits);
	if (nd == 0 || nd > 20 || strspn(digits, "0123456789") != nd) {
		return false;
	}
	nbytes = strlen(text);
	if (nbytes == 0 || nbytes >= 4000) {
		return false;
	}
	p = (const uint8_t *)text;
	end = p + nbytes;
	while (p < end) {
		uint32_t c;
		uint8_t code[2];
		unsigned n;

		if (!next_utf8(&p, end, &c) || c > 0xffff || nc >= sizeof(cps) / sizeof(cps[0])) {
			return false;
		}
		n = gsm_code(c, code);
		if (n == 0) {
			gsm = false;
		}
		units += n;
		cps[nc++] = c;
	}
	if (!gsm) {
		units = nc;
	}
	{
		bool multi = units > (gsm ? 160u : 70u);

		capacity = multi ? (gsm ? 153u : 67u) : (gsm ? 160u : 70u);
		out->ucs2 = !gsm;
		out->count = 0;
		while (first < nc) {
			size_t last = first, amount = 0;
			struct sms_part *part;
			uint8_t *d;
			size_t header = multi ? 6 : 0, header_septets = multi ? 7 : 0;
			size_t bit, off;

			if (out->count >= SMS_MAX_PARTS) {
				return false;
			}
			while (last < nc) {
				uint8_t code[2];
				size_t cost = gsm ? gsm_code(cps[last], code) : 1;

				if (amount + cost > capacity) {
					break;
				}
				amount += cost;
				last++;
			}
			if (last == first) {
				return false;
			}
			part = &out->parts[out->count];
			memset(part, 0, sizeof(*part));
			part->mr = (uint8_t)(first_mr + out->count);
			d = part->data;
			*d++ = (uint8_t)(0x21u | (multi ? 0x40u : 0u));
			*d++ = part->mr;
			*d++ = (uint8_t)nd;
			*d++ = intl ? 0x91 : 0x81;
			for (size_t i = 0; i < nd; i += 2) {
				uint8_t lo = (uint8_t)(digits[i] - '0');
				uint8_t hi = (uint8_t)((i + 1 < nd) ? digits[i + 1] - '0' : 15);

				*d++ = (uint8_t)(lo | (hi << 4));
			}
			*d++ = 0;                       /* TP-PID */
			*d++ = gsm ? 0 : 8;             /* TP-DCS: GSM 7-bit or UCS-2 */
			*d++ = (uint8_t)(gsm ? (amount + header_septets) : (amount * 2u + header));
			if (multi) {
				d[0] = 5;               /* UDHL */
				d[1] = 0;               /* IEI: concatenated 8-bit reference */
				d[2] = 3;               /* IEDL */
				d[3] = concat_ref;
				d[4] = 0;               /* total parts, filled after the loop */
				d[5] = (uint8_t)(out->count + 1);
			}
			bit = header_septets * 7;
			off = header;
			for (size_t i = first; i < last; i++) {
				if (gsm) {
					uint8_t code[2];
					unsigned n = gsm_code(cps[i], code);

					for (unsigned j = 0; j < n; j++, bit += 7) {
						set_septet(d, bit, code[j]);
					}
				} else {
					d[off++] = (uint8_t)(cps[i] >> 8);
					d[off++] = (uint8_t)cps[i];
				}
			}
			if (gsm) {
				part->len = (size_t)(d - part->data) + (bit + 7) / 8;
			} else {
				part->len = (size_t)(d - part->data) + off;
			}
			if (part->len > SMS_MAX_PDU) {
				return false;
			}
			out->count++;
			first = last;
		}
		if (multi) {
			for (size_t i = 0; i < out->count; i++) {
				size_t ud = 7u + (nd + 1u) / 2u;      /* UD starts after UDL */

				out->parts[i].data[ud + 4] = (uint8_t)out->count;
			}
		}
	}
	return out->count != 0;
}

static void
bcd_addr(const uint8_t *p, size_t nbytes, uint8_t toa, char *out, size_t cap)
{
	size_t o = 0;

	if ((toa & 0x70) == 0x10 && o + 1 < cap) {
		out[o++] = '+';
	}
	for (size_t i = 0; i < nbytes; i++) {
		uint8_t lo = p[i] & 15, hi = p[i] >> 4;

		if (lo < 10 && o + 1 < cap) {
			out[o++] = (char)('0' + lo);
		}
		if (hi < 10 && o + 1 < cap) {
			out[o++] = (char)('0' + hi);
		} else if (hi == 15 && i + 1 == nbytes) {
			/* filler */
		}
	}
	out[o < cap ? o : cap - 1] = 0;
}

static size_t
udh_parse(const uint8_t *ud, size_t udlen, bool *concat, uint16_t *ref, uint8_t *part, uint8_t *total)
{
	size_t udhl, pos;

	if (udlen < 1) {
		return 0;
	}
	udhl = ud[0];
	if (udhl + 1 > udlen) {
		return 0;
	}
	pos = 1;
	while (pos + 2 <= 1 + udhl) {
		uint8_t iei = ud[pos], iedl = ud[pos + 1];

		pos += 2;
		if (pos + iedl > 1 + udhl) {
			break;
		}
		if (iei == 0 && iedl >= 3) {
			*concat = true;
			*ref = ud[pos];
			*total = ud[pos + 1];
			*part = ud[pos + 2];
		}
		pos += iedl;
	}
	return udhl + 1;
}

bool
sms_decode_deliver(const uint8_t *tpdu, size_t len, char *sender, size_t sender_cap,
    char *text, size_t text_cap, bool *concat, uint16_t *ref, uint8_t *part, uint8_t *total,
    char *stamp, size_t stamp_cap)
{
	size_t p = 0, oa_len, oa_bytes, udhl = 0, ud_start;
	uint8_t first, toa, dcs, udl;
	bool udhi, ucs2, has_concat = false;
	uint16_t cref = 0;
	uint8_t cpart = 0, ctotal = 0;

	if (tpdu == NULL || len < 2 || sender == NULL || text == NULL) {
		return false;
	}
	first = tpdu[p++];
	if ((first & 3u) != 0) {
		return false;           /* SMS-DELIVER only */
	}
	udhi = (first & 0x40u) != 0;
	oa_len = tpdu[p++];
	if (oa_len == 0 || (size_t)oa_len > 20) {
		return false;
	}
	toa = tpdu[p++];
	oa_bytes = (oa_len + 1) / 2;
	if (p + oa_bytes + 2 + 7 + 1 > len) {
		return false;
	}
	bcd_addr(tpdu + p, oa_bytes, toa, sender, sender_cap);
	p += oa_bytes;
	p++;                            /* TP-PID */
	dcs = tpdu[p++];
	{
		uint8_t s[7];
		unsigned v[7];

		memcpy(s, tpdu + p, 7);
		p += 7;
		for (unsigned i = 0; i < 7; i++) {
			uint8_t b = s[i];

			if (i == 6) {
				b &= (uint8_t)~8u;
			}
			if ((b & 15) > 9 || (b >> 4) > 9) {
				return false;
			}
			v[i] = (unsigned)((b & 15) * 10 + (b >> 4));
		}
		if (stamp != NULL && stamp_cap != 0) {
			snprintf(stamp, stamp_cap, "%04u-%02u-%02u %02u:%02u:%02u%c%02u:%02u",
			    v[0] + (v[0] >= 90 ? 1900 : 2000), v[1], v[2], v[3], v[4], v[5],
			    s[6] & 8 ? '-' : '+', v[6] / 4, (v[6] % 4) * 15);
		}
	}
	udl = tpdu[p++];
	if (p > len) {
		return false;
	}
	{
		const uint8_t *ud = tpdu + p;
		size_t avail = len - p, ud_len = udl;

		if (ud_len > avail) {
			ud_len = avail;
		}
		ucs2 = ((dcs & 0x0cu) == 0x08u);
		ud_start = 0;
		if (udhi) {
			udhl = udh_parse(ud, ud_len, &has_concat, &cref, &cpart, &ctotal);
			if (udhl == 0) {
				return false;
			}
			ud_start = udhl;
		}
		if (ucs2) {
			size_t o = 0;

			text[0] = 0;
			if (ud_start >= ud_len) {
				return true;
			}
			for (size_t i = ud_start; i + 1 < ud_len; i += 2) {
				uint16_t ch = (uint16_t)((ud[i] << 8) | ud[i + 1]);

				if (!emit_utf8(text, text_cap, &o, ch)) {
					return false;
				}
			}
		} else {
			size_t hdr_septets = udhi ? ((udhl * 8 + 6) / 7) : 0;
			size_t count = udl > hdr_septets ? (size_t)udl - hdr_septets : 0;

			if (!gsm_decode(ud, hdr_septets * 7, count, text, text_cap)) {
				return false;
			}
		}
	}
	if (concat != NULL) {
		*concat = has_concat;
	}
	if (ref != NULL) {
		*ref = cref;
	}
	if (part != NULL) {
		*part = cpart;
	}
	if (total != NULL) {
		*total = ctotal;
	}
	return true;
}

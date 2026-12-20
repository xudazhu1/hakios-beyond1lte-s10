/*
 * sms_pdu: 3GPP TS 23.038 / TS 23.040 SMS PDU codec for the IMS SMS userland.
 * No modem or filesystem access; pure encode/decode.
 */
#ifndef HAKIOS_SMS_PDU_H
#define HAKIOS_SMS_PDU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SMS_MAX_PARTS 8
#define SMS_MAX_PDU 255

struct sms_part {
	uint8_t data[SMS_MAX_PDU];      /* SMS-SUBMIT TPDU only (no SMSC prefix) */
	size_t len;
	uint8_t mr;
};

struct sms_encoded {
	size_t count;
	bool ucs2;
	struct sms_part parts[SMS_MAX_PARTS];
};

/* Encode a UTF-8 text to one or more SMS-SUBMIT TPDUs to `to` (digits, optional leading '+').
 * Long text is split into a concatenated SMS (8-bit reference, UDH). Returns false on invalid
 * number, invalid UTF-8, non-BMP characters in UCS-2 mode or more than SMS_MAX_PARTS parts. */
bool sms_encode_utf8(const char *to, const char *text, uint8_t first_mr, uint8_t concat_ref,
    struct sms_encoded *out);

/* Decode an SMS-DELIVER TPDU (the TP-DU carried inside RP-DATA N->MS). Fills the sender (digits,
 * '+' for international), UTF-8 body, optional concat fields and the service-centre timestamp
 * ("YYYY-MM-DD HH:MM:SS+ZZ"). Returns false for unsupported or malformed PDUs. */
bool sms_decode_deliver(const uint8_t *tpdu, size_t len, char *sender, size_t sender_cap,
    char *text, size_t text_cap, bool *concat, uint16_t *ref, uint8_t *part, uint8_t *total,
    char *stamp, size_t stamp_cap);

#endif

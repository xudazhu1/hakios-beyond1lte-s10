/*
 * Shared MCC/MNC carrier-name resolver and radio-access labels for the cellular UI
 * (telephonyd, SpringBoard's status data and Settings).
 */
#ifndef HAKIOS_CARRIER_H
#define HAKIOS_CARRIER_H

#include <stddef.h>

/*
 * Map a PLMN such as "46011" (5 or 6 digits, separators ignored) to the operator's
 * display name. Unknown PLMNs keep their digits. `out` is always NUL-terminated
 * (empty when plmn is NULL/empty). Returns `out`.
 */
const char *hakios_carrier_name(const char *plmn, char *out, size_t out_size);

/*
 * Read the current operator name from the kernel (kern.hakios.cellular_plmn resolved
 * through the table above; falls back to kern.hakios.cellular_operator). Returns `out`.
 */
const char *hakios_current_operator(char *out, size_t out_size);

/* Radio-access labels from kern.hakios.cellular_radio (QMI numbering: 4 GSM, 5 UMTS, 8 LTE, 12 NR). */
const char *hakios_radio_rat(int radio);        /* "LTE", "UMTS", "GSM", "NR", "" */
const char *hakios_radio_mode(int radio);       /* "4G", "3G", "2G", "5G", "" */

#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * kern.opd2515.hotspot, shared by the kernel (Opd2515HwMon.cpp), the hotspot service (tools/tablet/opd-hotspot) and tests/hotspot_host_test.cpp.
 *
 * Reading gives OpdHotspotState, for everybody: it holds no name, no passphrase and no address. Root writes OpdHotspotSet. The console line
 * `s6 wifi ap on <name> <passphrase>` is for tests: it needs the USB cable, and a name with a space and a quote cannot be written there.
 */
#pragma once
#include <stdint.h>

#define OPD_HOTSPOT_VERSION  1u
#define OPD_HOTSPOT_NAME_MAX 32u
#define OPD_HOTSPOT_PASS_MIN 8u
#define OPD_HOTSPOT_PASS_MAX 63u

typedef struct {
    uint32_t version;
    uint8_t  on;                          /* 0: off, nothing below is looked at */
    uint8_t  nameLen, passLen;
    uint8_t  zero;
    uint32_t mhz;                         /* the channel while the tablet is in no network itself, 0 = the driver's choice; EINVAL if this
                                             country does not allow it */
    uint8_t  name[OPD_HOTSPOT_NAME_MAX];  /* bytes as they go on the air, no end mark */
    char     pass[OPD_HOTSPOT_PASS_MAX + 1u];
} OpdHotspotSet;

/* Why the access point is not on the air, or that it is. Numbers of ApWhy in Opd2515Wifi.cpp. */
enum {
    OPD_HOTSPOT_OFF = 0, OPD_HOTSPOT_WAITING = 1, OPD_HOTSPOT_UP = 2,
    OPD_HOTSPOT_RADAR = 3,                /* the tablet's own network is on a channel that needs radar detection */
    OPD_HOTSPOT_CHANNEL = 4,              /* or on another one that cannot be used, or not in this country */
    OPD_HOTSPOT_FIRMWARE = 5,             /* the Wi-Fi processor refused; after three times it is not asked again (want = 0) */
    OPD_HOTSPOT_RESTART = 6,              /* the Wi-Fi processor was restarted while the hotspot was wanted (want = 0) */
};

typedef struct {
    uint32_t version;
    uint8_t  radio;                       /* Wi-Fi is switched on in macOS */
    uint8_t  ready;                       /* the driver can take a start */
    uint8_t  joined;                      /* the tablet itself is in a network */
    uint8_t  want, up, why;               /* want: the driver has been told to and still tries */
    uint8_t  clients, maxClients;
    uint8_t  stuck;                       /* the firmware did not let go of the last one: Wi-Fi must be restarted first */
    uint8_t  zero[3];
    uint32_t mhz;                         /* 0 while it is not up */
    uint32_t starts, moves, failures;
    char     ifname[16];                  /* empty before the first start, and until macOS has made the interface */
} OpdHotspotState;

#ifdef __cplusplus
static_assert(sizeof(OpdHotspotSet) == 108u && sizeof(OpdHotspotState) == 48u, "part of the interface");
#endif

static inline int opdHotspotNameOk(uint32_t len) { return len >= 1u && len <= OPD_HOTSPOT_NAME_MAX; }

/* IEEE 802.11-2020 J.4.1: 8 to 63 characters, each from 32 to 126 */
static inline int opdHotspotPassOk(const char *pass, uint32_t len) {
    if (len < OPD_HOTSPOT_PASS_MIN || len > OPD_HOTSPOT_PASS_MAX) return 0;
    for (uint32_t i = 0u; i < len; ++i) if (pass[i] < 32 || pass[i] > 126) return 0;
    return 1;
}

static inline int opdHotspotSetOk(const OpdHotspotSet *s) {
    if (s->version != OPD_HOTSPOT_VERSION || s->on > 1u || s->zero != 0u) return 0;
    return s->on == 0u || (opdHotspotNameOk(s->nameLen) && opdHotspotPassOk(s->pass, s->passLen));
}

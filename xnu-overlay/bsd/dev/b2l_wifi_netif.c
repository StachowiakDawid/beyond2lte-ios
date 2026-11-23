/* SPDX-License-Identifier: BSD-2-Clause
 * The Wi-Fi station as a network interface of this kernel: an Ethernet-family
 * ifnet named en0. Frames come from and go to iokit/Kernel/arm/B2LWifi.cpp
 * (the BCM4375 driver); association and keys are the firmware's business, so
 * to the stack this is a plain Ethernet card whose cable is plugged in when
 * the station is joined.
 *
 * Also here: a static IPv4 configuration from inside the kernel (address,
 * netmask and default route), for `adb shell wifi ip`, in case nothing in
 * user space configures the interface.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/if_var.h>
#include <net/ethernet.h>
#include <net/if_ether.h>
#include <net/kpi_interface.h>
#include <net/bpf.h>
#include <net/dlil.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet/in_var.h>
#include <libkern/OSAtomic.h>

#define B2L_WIFI_MAX_FRAME 1600

int b2l_wifi_xmit(const uint8_t *frame, uint32_t len);       /* B2LWifi.cpp */
int b2l_wifi_netif_attach(const uint8_t mac[6]);
int b2l_wifi_netif_attached(void);
void b2l_wifi_netif_input(const uint8_t *frame, uint32_t len);
void b2l_wifi_netif_link(int up);
int b2l_wifi_netif_ip(uint32_t address, uint32_t mask, uint32_t gateway, int *route_error);
void b2l_wifi_netif_counts(uint32_t *in, uint32_t *out, uint32_t *dropped);

static ifnet_t b2l_wifi_ifp;
static uint32_t b2l_wifi_in, b2l_wifi_out, b2l_wifi_dropped;
static uint8_t b2l_wifi_tx_frame[B2L_WIFI_MAX_FRAME];

/* The interface's one starter thread: every queued frame to the driver. */
static void
b2l_wifi_start_output(ifnet_t ifp)
{
	mbuf_t m;

	while (ifnet_dequeue(ifp, &m) == 0) {
		size_t len = mbuf_pkthdr_len(m);
		if (len >= ETHER_HDR_LEN && len <= sizeof(b2l_wifi_tx_frame) &&
		    mbuf_copydata(m, 0, len, b2l_wifi_tx_frame) == 0 &&
		    b2l_wifi_xmit(b2l_wifi_tx_frame, (uint32_t)len) == 0) {
			b2l_wifi_out++;
		} else {
			b2l_wifi_dropped++;
		}
		mbuf_freem(m);
	}
}

static errno_t
b2l_wifi_ioctl(ifnet_t ifp, unsigned long command, void *data)
{
	switch (command) {
	case SIOCSIFFLAGS:
		/* Up is all it takes: the driver runs whether or not the stack looks. */
		return ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;           /* the firmware passes all multicast of the BSS up */
	default:
		return ether_ioctl(ifp, (u_int32_t)command, data);
	}
}

static void
b2l_wifi_link_event(ifnet_t ifp, u_int32_t code)
{
	struct {
		struct kern_event_msg header;
		u_int32_t unit;
		char if_name[IFNAMSIZ];
	} event;

	bzero(&event, sizeof(event));
	event.header.total_size = sizeof(event);
	event.header.vendor_code = KEV_VENDOR_APPLE;
	event.header.kev_class = KEV_NETWORK_CLASS;
	event.header.kev_subclass = KEV_DL_SUBCLASS;
	event.header.event_code = code;
	event.header.event_data[0] = ifnet_family(ifp);
	event.unit = (u_int32_t)ifnet_unit(ifp);
	strlcpy(event.if_name, ifnet_name(ifp), IFNAMSIZ);
	ifnet_event(ifp, &event.header);
}

int
b2l_wifi_netif_attached(void)
{
	return b2l_wifi_ifp != NULL;
}

void
b2l_wifi_netif_counts(uint32_t *in, uint32_t *out, uint32_t *dropped)
{
	*in = b2l_wifi_in;
	*out = b2l_wifi_out;
	*dropped = b2l_wifi_dropped;
}

/* Once per boot. 0, or an errno. */
int
b2l_wifi_netif_attach(const uint8_t mac[6])
{
	static const char unique[] = "b2l-bcm4375";
	struct ifnet_init_eparams init;
	ifnet_t ifp = NULL;
	errno_t error;

	if (b2l_wifi_ifp != NULL) {
		return 0;
	}
	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.uniqueid = unique;
	init.uniqueid_len = sizeof(unique) - 1;
	init.name = "en";
	init.unit = 0;
	init.family = IFNET_FAMILY_ETHERNET;
	init.type = IFT_ETHER;
	init.start = b2l_wifi_start_output;
	init.demux = ether_demux;
	init.add_proto = ether_add_proto;
	init.del_proto = ether_del_proto;
	init.check_multi = ether_check_multi;
	init.framer_extended = ether_frameout_extended;
	init.ioctl = b2l_wifi_ioctl;
	init.broadcast_addr = etherbroadcastaddr;
	init.broadcast_len = ETHER_ADDR_LEN;
	error = ifnet_allocate_extended(&init, &ifp);
	if (error != 0) {
		printf("B2L WIFI: netif: ifnet_allocate_extended failed error=%d\n", error);
		return error;
	}
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_mtu(ifp, ETHERMTU);
	ifnet_set_baudrate(ifp, 54000000);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
	error = ifnet_attach(ifp, NULL);
	if (error != 0) {
		printf("B2L WIFI: netif: ifnet_attach failed error=%d\n", error);
		ifnet_release(ifp);
		return error;
	}
	ifnet_set_lladdr(ifp, mac, ETHER_ADDR_LEN);
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	b2l_wifi_ifp = ifp;
	printf("B2L WIFI: netif: %s%d attached\n", ifnet_name(ifp), ifnet_unit(ifp));
	return 0;
}

/* One received Ethernet frame to the stack. */
void
b2l_wifi_netif_input(const uint8_t *frame, uint32_t len)
{
	ifnet_t ifp = b2l_wifi_ifp;
	struct ifnet_stat_increment_param stats;
	unsigned int chunks = 1;
	mbuf_t m = NULL;

	if (ifp == NULL || len < ETHER_HDR_LEN || len > B2L_WIFI_MAX_FRAME || !(ifnet_flags(ifp) & IFF_UP)) {
		return;
	}
	if (mbuf_allocpacket(MBUF_DONTWAIT, len, &chunks, &m) != 0 || m == NULL) {
		b2l_wifi_dropped++;
		return;
	}
	if (mbuf_copyback(m, 0, len, frame, MBUF_DONTWAIT) != 0) {
		mbuf_freem(m);
		b2l_wifi_dropped++;
		return;
	}
	mbuf_pkthdr_setrcvif(m, ifp);
	mbuf_pkthdr_setheader(m, mbuf_data(m));
	mbuf_setdata(m, (char *)mbuf_data(m) + ETHER_HDR_LEN, len - ETHER_HDR_LEN);
	mbuf_pkthdr_setlen(m, len - ETHER_HDR_LEN);
	bzero(&stats, sizeof(stats));
	stats.packets_in = 1;
	stats.bytes_in = len;
	if (ifnet_input(ifp, m, &stats) == 0) {
		b2l_wifi_in++;
	} else {
		b2l_wifi_dropped++;
	}
}

void
b2l_wifi_netif_link(int up)
{
	ifnet_t ifp = b2l_wifi_ifp;

	if (ifp == NULL) {
		return;
	}
	b2l_wifi_link_event(ifp, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF);
}

/* Address, netmask and default route, all in host byte order. 0, or the
 * errno of setting the address; *route_error is that of the route. */
int
b2l_wifi_netif_ip(uint32_t address, uint32_t mask, uint32_t gateway, int *route_error)
{
	ifnet_t ifp = b2l_wifi_ifp;
	struct in_aliasreq alias;
	struct sockaddr_in dst, gw, netmask;
	socket_t so = NULL;
	errno_t error;

	*route_error = 0;
	if (ifp == NULL) {
		return ENXIO;
	}
	ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	error = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	if (error != 0) {
		return error;
	}
	bzero(&alias, sizeof(alias));
	snprintf(alias.ifra_name, sizeof(alias.ifra_name), "%s%d", ifnet_name(ifp), ifnet_unit(ifp));
	alias.ifra_addr.sin_len = alias.ifra_mask.sin_len = alias.ifra_broadaddr.sin_len = sizeof(struct sockaddr_in);
	alias.ifra_addr.sin_family = alias.ifra_mask.sin_family = alias.ifra_broadaddr.sin_family = AF_INET;
	alias.ifra_addr.sin_addr.s_addr = htonl(address);
	alias.ifra_mask.sin_addr.s_addr = htonl(mask);
	alias.ifra_broadaddr.sin_addr.s_addr = htonl(address | ~mask);
	error = sock_ioctl(so, SIOCAIFADDR, &alias);
	sock_close(so);
	if (error != 0 || gateway == 0) {
		return error;
	}
	bzero(&dst, sizeof(dst));
	dst.sin_len = sizeof(dst);
	dst.sin_family = AF_INET;
	netmask = dst;
	gw = dst;
	gw.sin_addr.s_addr = htonl(gateway);
	(void)rtrequest(RTM_DELETE, (struct sockaddr *)&dst, NULL, (struct sockaddr *)&netmask, RTF_GATEWAY | RTF_STATIC, NULL);
	*route_error = rtrequest(RTM_ADD, (struct sockaddr *)&dst, (struct sockaddr *)&gw, (struct sockaddr *)&netmask,
	    RTF_UP | RTF_GATEWAY | RTF_STATIC, NULL);
	return 0;
}

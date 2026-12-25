/* SPDX-License-Identifier: BSD-2-Clause
 * A static IPv4 configuration of en0 from inside the kernel (address,
 * netmask and default route), for `adb shell wifi ip`, in case nothing in
 * user space configures the interface.
 *
 * en0 itself is bsd/dev/b2l_hakios_net.c's (from the Galaxy S10 port, which
 * has it from HakiOS): an Ethernet-family interface that says it is Wi-Fi,
 * with IOKit services that wifid and configd find (B2LHakiosWLAN.cpp).
 * iokit/Kernel/arm/B2LWifi.cpp is its link.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/kpi_socket.h>
#include <net/if.h>
#include <net/kpi_interface.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet/in_var.h>

int b2l_wifi_netif_ip(uint32_t address, uint32_t mask, uint32_t gateway, int *route_error);

/* Address, netmask and default route, all in host byte order. 0, or the
 * errno of setting the address; *route_error is that of the route. */
int
b2l_wifi_netif_ip(uint32_t address, uint32_t mask, uint32_t gateway, int *route_error)
{
	ifnet_t ifp = NULL;
	struct in_aliasreq alias;
	struct sockaddr_in dst, gw, netmask;
	socket_t so = NULL;
	errno_t error;

	*route_error = 0;
	if (ifnet_find_by_name("en0", &ifp) != 0 || ifp == NULL) {
		return ENXIO;
	}
	ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	bzero(&alias, sizeof(alias));
	snprintf(alias.ifra_name, sizeof(alias.ifra_name), "%s%d", ifnet_name(ifp), ifnet_unit(ifp));
	ifnet_release(ifp);
	error = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	if (error != 0) {
		return error;
	}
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

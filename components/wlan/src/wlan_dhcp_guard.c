#include <rtthread.h>
#include <stdbool.h>

#if defined(RT_USING_LWIP) && defined(RT_LWIP_DHCP)
#include <ipc/workqueue.h>
#include <wlan_workqueue.h>
#include <lwip/dhcp.h>
#include <lwip/ip4_addr.h>
#include <lwip/netif.h>
#include <lwip/prot/dhcp.h>
#include <lwip/sys.h>
#include <lwip/tcpip.h>

extern err_t __real_dhcp_start(struct netif *netif);
extern void __real_dhcp_stop(struct netif *netif);
extern void __real_netif_set_addr(struct netif *netif, const ip4_addr_t *ipaddr,
                                  const ip4_addr_t *netmask, const ip4_addr_t *gw);

static bool tcpip_lock_held(void)
{
#if LWIP_TCPIP_CORE_LOCKING
    return sys_mutex_valid(&lock_tcpip_core) && lock_tcpip_core->owner == rt_thread_self();
#else
    return false;
#endif
}

static bool is_wlan_workqueue_thread(void)
{
    struct rt_workqueue *wq = rt_wlan_get_workqueue();
    return wq && wq->work_thread == rt_thread_self();
}

static bool dhcp_already_negotiating(struct netif *netif)
{
    struct dhcp *dhcp = netif ? netif_dhcp_data(netif) : RT_NULL;
    return dhcp && dhcp->pcb_allocated != 0 &&
           dhcp->state != DHCP_STATE_OFF && dhcp->state != DHCP_STATE_INIT;
}

err_t __wrap_dhcp_start(struct netif *netif)
{
    bool locked = false;
    bool from_wlan_wq = is_wlan_workqueue_thread();
#if LWIP_TCPIP_CORE_LOCKING
    if (sys_mutex_valid(&lock_tcpip_core) && !tcpip_lock_held())
    {
        LOCK_TCPIP_CORE();
        locked = true;
    }
#endif
    err_t err;
    /* SDK wlan_lwip.c calls netif_set_link_up() (which already starts DHCP via
     * dhcp_network_changed() when coming out of INIT) and then immediately calls
     * dhcp_start() from the wlan_job workqueue without holding lock_tcpip_core.
     * Serialize all direct DHCP mutations under the lwIP core lock and skip the
     * redundant restart if DHCP is already active/bound on this link. */
    if (from_wlan_wq && netif && netif_is_link_up(netif) && dhcp_already_negotiating(netif))
        err = ERR_OK;
    else
        err = __real_dhcp_start(netif);
#if LWIP_TCPIP_CORE_LOCKING
    if (locked) UNLOCK_TCPIP_CORE();
#endif
    return err;
}

void __wrap_dhcp_stop(struct netif *netif)
{
    bool locked = false;
#if LWIP_TCPIP_CORE_LOCKING
    if (sys_mutex_valid(&lock_tcpip_core) && !tcpip_lock_held())
    {
        LOCK_TCPIP_CORE();
        locked = true;
    }
#endif
    __real_dhcp_stop(netif);
#if LWIP_TCPIP_CORE_LOCKING
    if (locked) UNLOCK_TCPIP_CORE();
#endif
}

void __wrap_netif_set_addr(struct netif *netif, const ip4_addr_t *ipaddr,
                           const ip4_addr_t *netmask, const ip4_addr_t *gw)
{
    bool locked = false;
#if LWIP_TCPIP_CORE_LOCKING
    if (sys_mutex_valid(&lock_tcpip_core) && !tcpip_lock_held())
    {
        LOCK_TCPIP_CORE();
        locked = true;
    }
#endif
    __real_netif_set_addr(netif, ipaddr, netmask, gw);
#if LWIP_TCPIP_CORE_LOCKING
    if (locked) UNLOCK_TCPIP_CORE();
#endif
}
#endif

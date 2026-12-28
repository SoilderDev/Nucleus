#ifndef _RTNETLINK_H
#define _RTNETLINK_H

#include <nucleus/net/ip.h>

// Numbers of NETLINK_ROUTE

#define RTM_NEWLINK  16
#define RTM_DELLINK  17
#define RTM_GETLINK  18
#define RTM_SETLINK  19
#define RTM_NEWADDR  20
#define RTM_DELADDR  21
#define RTM_GETADDR  22
#define RTM_NEWROUTE 24
#define RTM_DELROUTE 25
#define RTM_GETROUTE 26
#define RTM_NEWNEIGH 28
#define RTM_DELNEIGH 29
#define RTM_GETNEIGH 30
#define RTM_GETRULE  34
#define RTM_MAX      123

#define RTNLGRP_LINK        1
#define RTNLGRP_NEIGH       3
#define RTNLGRP_IPV4_IFADDR 5
#define RTNLGRP_IPV4_ROUTE  7
#define RTNLGRP_IPV6_IFADDR 9
#define RTNLGRP_IPV6_ROUTE  11
#define RTNLGRP_MAX         36

// Tell programs that listen. The lists have to be stable, so with rtnl_lock().
void rtmsg_ifa(u16 type, struct inet_ifaddr* ifa);
void rtmsg_fib(u16 type, struct fib_info* route);
void rtmsg_neigh(u16 type, struct neighbour* n);     // can be called anywhere

#endif // _RTNETLINK_H

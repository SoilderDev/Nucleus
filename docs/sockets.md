# Sockets

`kernel/net/`, `<nucleus/net/socket.h>`

| File | Contents |
|---|---|
| `socket.c` | What all families share: files, options, credentials, passing descriptors |
| `unix.c` | `AF_UNIX`: stream, datagram and seqpacket |
| `netlink.c` | `AF_NETLINK`: delivery, multicast groups, dumps, attributes |
| `genetlink.c` | `NETLINK_GENERIC`: only the controller, which lists the families |
| `diag.c` | `NETLINK_SOCK_DIAG`: the lists of sockets that `ss` shows. TCP and UDP register themselves in `inet/diag.c` |
| `uevent.c` | `NETLINK_KOBJECT_UEVENT`: a message for every [device](sysfs.md#messages-about-devices) that comes or goes |

`AF_INET`, `AF_INET6`, `AF_PACKET` and `NETLINK_ROUTE` belong to the [network](networking.md).

## UNIX sockets

Names can be paths, abstract (starting with a zero byte) or chosen automatically. `SCM_RIGHTS`, `SCM_CREDENTIALS`, `SO_PEERCRED` and `SO_PASSCRED` work. Sockets that are only reachable through each other's queues are collected when another UNIX socket is closed.

## Netlink

A kernel protocol fills in a `struct netlink_protocol` and passes it to `netlink_register`. Its `request` function handles one message and adds answers to `request->reply`:

- Start each answer with `nl_start`, add attributes with the `nl_put` functions, and finish it with `nl_end`.
- Read attributes of the request with `nl_find`.
- For a dump, add one message for each object. The end marker, acknowledgements and errors are sent by the core, which also spreads long dumps over several datagrams.

`netlink_broadcast` sends a message to everybody who listens to a multicast group.

## Adding a family

Call `sock_register` with a `net_proto_family`. Its `create` function sets `sock->ops` and can keep its state in `sock->sk`, which `release` frees.

`sendmsg` and `recvmsg` get kernel buffers. Add control messages for the program with `put_cmsg`. Leave operations you do not support `NULL`.

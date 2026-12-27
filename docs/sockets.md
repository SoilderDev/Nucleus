# Sockets

`kernel/net/`, `<nucleus/net/socket.h>`

| File | Contents |
|---|---|
| `socket.c` | What all families share: files, options, credentials, passing descriptors |
| `unix.c` | `AF_UNIX`: stream, datagram and seqpacket |
| `netlink.c` | `AF_NETLINK`: delivery, multicast groups, dumps, attributes |
| `rtnetlink.c` | `NETLINK_ROUTE`: answers questions about the only interface, a loopback device that is down |
| `genetlink.c` | `NETLINK_GENERIC`: only the controller, which lists the families |
| `uevent.c` | `NETLINK_KOBJECT_UEVENT`: a message for every [device](sysfs.md#messages-about-devices) that comes or goes |

There are no internet protocols, so `socket(AF_INET, ...)` fails with `EAFNOSUPPORT`.

## UNIX sockets

Names can be paths, abstract (starting with a zero byte) or chosen automatically. `SCM_RIGHTS`, `SCM_CREDENTIALS`, `SO_PEERCRED` and `SO_PASSCRED` work. Sockets that are only reachable through each other's queues are collected when another UNIX socket is closed.

## Netlink

A kernel protocol fills in a `struct netlink_protocol` and passes it to `netlink_register`. Its `request` function handles one message and adds answers to `request->reply`:

- Start each answer with `nl_start`, add attributes with the `nl_put` functions, and finish it with `nl_end`.
- Read attributes of the request with `nl_find`.
- For a dump, add one message for each object. The end marker, acknowledgements and errors are sent by the core.

`netlink_broadcast` sends a message to everybody who listens to a multicast group.

## Adding a family

Call `sock_register` with a `net_proto_family`. Its `create` function sets `sock->ops` and can keep its state in `sock->sk`, which `release` frees.

`sendmsg` and `recvmsg` get kernel buffers. Leave operations you do not support `NULL`.

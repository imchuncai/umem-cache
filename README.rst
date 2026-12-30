.. SPDX-License-Identifier: GPL-2.0-only
.. Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

==========
Umem-cache
==========

Umem-cache is a user-space key-value cache. Its goal is to be the best in the world.

In benchmark tests with Zipf-based distribution and KV size within 8KB,
Umem-cache achieved a 10% higher hit rate and 50% higher hit throughput
compared to Memcached and Redis.

Multilingual 多语言
==================

- `简体中文 <https://github.com/imchuncai/umem-cache/tree/master/Documentation/translations/zh_CN/README.rst>`_

Features
========

Strong Consistency
------------------

The cached data is fully synchronized with the backend database.

In other words, you won't get staled data.

See `consistency.rst <https://github.com/imchuncai/umem-cache/tree/master/Documentation/consistency.rst>`_ .

Anti-dogpiling
--------------

We have built-in anti-dogpiling.

Dogpiling is the effect you get when a hot key first coming into the cache, and
everyone rushes to cache it, which puts pressure on the fallback database. The
anti-dogpiling tries to mitigate this by only let one connection have the
permission to do the cache work.

Memory Fragmentation
--------------------

We don't have memory fragmentation issues.

We compact the memory layout by moving the storage locations of key-value pairs.

Strictly Control Memory Usage
-----------------------------

We fully respect user configurations. We have precise control over memory
usage (including the memory footprint of hash tables), and increasing the
number of key-value pairs does not lead to additional memory consumption, and
the size of the hash table is dynamically adjusted based on the number of
key-value pairs managed.

Eviction Algorithm
------------------

The cache eviction algorithm follows the `S3-FIFO <https://s3fifo.com>`_ algorithm.

Multi-threaded
--------------

We offer multi-threaded configurations to fully utilize the machine's performance.

We will not create any threads other than the main thread and the worker threads
specified in the configuration.

Lock Free
---------

Our multi-threaded solution is lock-free, so there is no situation where
performance will decrease as the number of threads increases.

TLS
---

We offer an optional TLS configuration that uses mTLS authentication.

Cluster
-------

We offer optional cluster configuration, which is implement under the guidance
of the raft consensus algorithm, ensures consistency and availability.

- WARN: ipv6 link-local address is not supported.
- WARN: do not add servers that are already in use to the cluster.
- WARN: do not restart nodes, instead, remove it from the cluster and then add it back.
- WARN: domain name resolution is not supported.
- NOTE: check our changes to raft at `raft-paper.rst <https://github.com/imchuncai/umem-cache/tree/master/Documentation/raft-paper.rst>`_ .
- NOTE: every machine in the cluster should be built using the same THREAD_NR and MEM_LIMIT.

Arbitrary Key And Value
-----------------------

Keys and values are arbitrary byte arrays, except key is at most 255 bytes for
singleton and at most 247 bytes for cluster.

Running Requirements
====================

- 64bit linux
- linux 3.15 or later (not verified)
- linux 4.17 or later is required for tls (not verified)
- require ktls enabled for tls

Build
=====

- GCC is required
- gnutls 3.5.6 or later is required for tls
- Go is required for make check

::

	cd umem-cache
	make RAFT=0 TLS=0 THREAD_NR=4 MAX_CONN=512 MEM_LIMIT=104857600 TCP_TIMEOUT=3000
	make check RAFT=0 TLS=0
	./umem-cache 10047

Tests
=====

- functional tests: `umem-cache-client-Go <https://github.com/imchuncai/umem-cache-client-Go>`_
- benchmark  tests: `umem-cache-benchmark <https://github.com/imchuncai/umem-cache-benchmark>`_
- cluster benchmark tests: the plan has been postponed to 2027

Tools
=====

`umem-cache-toy <https://github.com/imchuncai/umem-cache-toy>`_
---------------------------------------------------------------

A toy CLI for experimenting with Umem-cache.

`umem-cache-ctl <https://github.com/imchuncai/umem-cache-ctl>`_
---------------------------------------------------------------

A CLI tool for managing and operating Umem-cache.

Client Protocol
===============

- Unless otherwise specified, this protocol is little-endian.
- Client should connect to the server using tcp over ipv6.

CONNECT
-------
::

	[             OUT              ] [ IN  ]
	[command] [reserved] [thread-id] [error]
	[   1   ] [   3    ] [    4    ] [  1  ]

	NOTE: [command] is 0
	NOTE: [error] is always 0

CONFIG
------
::

	[  OUT  ] [                     IN                      ]
	[command] [version] [mem-limit] [thread-nr] [tcp-timeout]
	[   1   ] [   8   ] [    8    ] [    4    ] [     4     ]

	[                        IN                         ]
	[max-conn] [raft] [joined-cluster] [admin] [reserved]
	[   4    ] [ 1  ] [      1       ] [  1  ] [   1    ]

	NOTE: [command] is 1

TLS_REINIT
----------
::

	[  OUT  ] [ IN  ]
	[command] [error]
	[   1   ] [  1  ]

	NOTE: [command] is 2

Client Protocol (Build With Raft)
=================================

- Unless otherwise specified, this protocol is little-endian
- Client should connect to the server using tcp over ipv6
- Client should use admin port(running_port + 1), if the proto is tagged (ADMIN)
- Check `service_proto.h <https://github.com/imchuncai/umem-cache/tree/master/service_proto.h>`_ for command code
- Check `consistency.rst <https://github.com/imchuncai/umem-cache/tree/master/Documentation/consistency.rst>`_ for cache workflow

CONNECT
-------
::

	[             OUT              ] [ IN  ]
	[command] [reserved] [thread-id] [error]
	[   1   ] [   3    ] [    4    ] [  1  ]

	NOTE: [error] is always 0

CONFIG
------
::

	[  OUT  ] [                     IN                      ]
	[command] [version] [mem-limit] [thread-nr] [tcp-timeout]
	[   1   ] [   8   ] [    8    ] [    4    ] [     4     ]

	[                         IN                         ]
	[max-conn] [raft] [joined-cluster] [admin] [warmed-up]
	[   4    ] [ 1  ] [      1       ] [  1  ] [    1    ]

TLS_REINIT
----------
::

	[  OUT  ] [ IN  ]
	[command] [error]
	[   1   ] [  1  ]

	NOTE: [error] is always 0

=MACHINE=
---------
::

	[sin6-address] [sin6-port] [reserved] [order] [id] [stability] [version]
	[     16     ] [    2    ] [   2    ] [  4  ] [8 ] [    8    ] [   8   ]

	WARN: sin6-port uses network byte order which is big-endian
	NOTE: machine with lower [stability] is more stable
	NOTE: machine is available if ((stability & 1) == 1)

REQUEST-VOTE (INTERNAL)
-----------------------
::

	[                                   OUT                                    ]
	[command] [pre-vote] [reserved] [candidate-id] [term] [log-index] [log-term]
	[   1   ] [   1    ] [   6    ] [     8      ] [ 8  ] [    8    ] [   8    ]

	[                 IN                 ]
	[term] [granted] [pre-vote] [reserved]
	[ 8  ] [   1   ] [   1    ] [   6    ]

APPEND-LOG (INTERNAL)
---------------------
::

	[                                   OUT                                    ]
	[command] [type] [reserved] [machines-size] [term] [leader-id] [follower-id]
	[   1   ] [ 1  ] [   6    ] [      8      ] [ 8  ] [    8    ] [     8     ]

	[                                  OUT                                  ]
	[log-index] [log-term] [version] [next-machine-version] [next-machine-id]
	[    8    ] [   8    ] [   8   ] [         8          ] [       8       ]

	[                        OUT                         ] [           IN            ]
	[new-machine-nr] [distinct-machine-nr] [   machines  ] [term] [applied] [reserved]
	[      4       ] [         4         ] [=MACHINE= * n] [ 8  ] [   1   ] [   7    ]

HEARTBEAT / LOG-APPLIED-CHECK (INTERNAL)
----------------------------------------
::

	[          OUT            ] [           IN            ]
	[command] [reserved] [term] [term] [applied] [reserved]
	[   1   ] [   7    ] [ 8  ] [ 8  ] [   1   ] [   7    ]

INIT-CLUSTER / CHANGE-CLUSTER (ADMIN)
-------------------------------------
::

	[                       OUT                        ] [ IN  ]
	[command] [reserved] [machines-size] [   machines  ] [error]
	[   1   ] [   7    ] [      8      ] [=MACHINE= * n] [  1  ]

	WARN: for init, make sure the request is sent to the first machine
	WARN: for machines that are newly added, it is recommended to verify
	      that they have not yet learned information about the leader first
	WARN: for machines that are not newly added, their data must remain
	      consistent with the data in the CLUSTER response
	NOTE: [error] is always 0, client should check whether the cluster is really changed
	NOTE: n should be a power of 2 and at least 4
	NOTE: use duplicate machines is not allowed
	NOTE: for adjust, change majority members is not allowed
	NOTE: for grow, only append the same number of members is allowed
	NOTE: for shrink, only reduce the number of members by half is allowed

LEADER
------
::

	[  OUT  ] [                    IN                     ]
	[command] [sin6-address] [sin6-port] [error] [reserved]
	[   1   ] [     16     ] [    2    ] [  1  ] [   1    ]

	WARN: sin6-port uses network byte order which is big-endian
	NOTE: [error] 0 for success, 1 for lost leader

CLUSTER
-------
::

	[  OUT  ] [                           IN                            ]
	[command] [type] [reserved] [machines-size] [version] [  machines   ]
	[   1   ] [ 1  ] [   7    ] [      8      ] [   8   ] [=MACHINE= * n]

	NOTE: check `log.h <https://github.com/imchuncai/umem-cache/tree/master/log.h>`_ for type

=APPROVAL=
----------
::

	[           IN           ]
	[version] [approval-count]
	[   8   ] [      8       ]

AUTHORITY
---------
::

	                       [    ASYNC    ] [  ASYNC   ]
	[  OUT  ]              [     OUT     ]
	[command] [=APPROVAL=] [request-count] [=APPROVAL=]
	[   1   ]              [      1      ]

Cache Protocol
==============

Use the following protocol to interact with the thread after connecting to the target thread.

- Unless otherwise specified, this protocol is little-endian
- check `conn.h <https://github.com/imchuncai/umem-cache/tree/master/conn.h>`_ for command code

=CMD=
-----
::

	[             OUT             ]
	[command] [key-size] [  key   ]
	[   1   ] [   1    ] [key-size]

CMD-GET-OR-SET
--------------
::

	                           [[hit] == 1] [      [hit] == 0       ]
	        [       IN       ] [    IN    ] [          OUT          ]
	[=CMD=] [value-size] [hit] [  value   ] [value-size] [  value   ]
	        [    8     ] [ 1 ] [value-size] [    8     ] [value-size]

CMD-DEL
-------
::

	        [ IN  ]
	[=CMD=] [error]
	        [  1  ]

	Note: [error] is always 0

CMD-STATS
---------
::

	        [                            IN                             ]
	[=CMD=] [nanoseconds] [connects] [disconnects] [hits] [misses] [dels]
	        [     8     ] [   8    ] [     8     ] [ 8  ] [  8   ] [ 8  ]

===========  ================================
Name         Meaning
===========  ================================
nanoseconds  nanoseconds since server startup
connects     number of accepted connections
disconnects  number of disconnect connections
hits         number of hits
misses       number of misses
dels         number of delete requests
===========  ================================

Key Dispatch
============

We use client side hash to dispatch keys to threads.

Client should use MurmurHash3_x64_128 with seed 74 as hash method, and process
the input data in little-endian byte order. Then use the first 64 bits of the
hash value to dispatch keys to threads. The dispatch method is
`Lemire's reduction method <https://lemire.me/blog/2016/06/27/a-fast-alternative-to-the-modulo-reduction>`_ .

Cluster Member Dispatch
-----------------------

Keys in the cluster differ from those in the singleton, they have an 8-byte
prefix version, and use little-endian byte order. This prefix version should
not pass to the hash method.

Client should use MurmurHash3_x64_128 with seed 74 as hash method, and process
the input data in little-endian byte order. Then use the second 64 bits of the
hash value to dispatch keys to the members. The dispatch method is bitwise
modulo. The key's version is the version of the member. If the member is
unavailable, the key should be dispatched to the the next available member, and
the version of the key should remain unchanged. And the members should be
considered as arranged in a ring.

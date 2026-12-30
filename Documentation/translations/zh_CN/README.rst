.. SPDX-License-Identifier: GPL-2.0-only
.. Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

==========
Umem-cache
==========

Umem-cache是一个用户空间键值对缓存。它的目标是做到全世界最好。

在基于Zipf分布且键值对大小在8KB以内的基准测试中，与Memcached和Redis相比，
Umem-cache的命中率高出10%，命中吞吐量高出50%。

Multilingual 多语言
==================

- `简体中文 <https://github.com/imchuncai/umem-cache/tree/master/Documentation/translations/zh_CN/README.rst>`_

特性
====

强一致
------

缓存数据能够与后端数据库保持完全同步。换言之，你不会取到旧数据。请查看
`consistency.rst <https://github.com/imchuncai/umem-cache/tree/master/Documentation/translations/zh_CN/consistency.rst>`_

反缓存击穿
---------

反缓存击穿是内置的。

缓存击穿是指当某个热键首次进入缓存时，每个人都争相将其缓存，从而给后方数据库带来压力。
反缓存击穿通过仅允许一个连接执行缓存工作来避免这种情况。

内存碎片化
---------

我们没有内存碎片化问题，我们会通过移动键值对的存储位置来紧凑化内存布局。

严格控制内存使用
--------------

我们充分尊重用户的配置。我们对内存使用（包括哈希表的内存占用）进行精确控制，
增加键值对的数量不会导致额外的内存消耗，并且哈希表的大小是根据管理的键值对的数量动态调整的。

缓存淘汰算法
----------

缓存淘汰算法遵循 `S3-FIFO <https://s3fifo.com>`_ 算法。

多线程
------

我们提供多线程配置以充分发挥机器的性能。除了主线程和配置指定的工作线程外，我们不会创建其他线程。

无锁
----

我们的多线程方案是无锁的，不存在随着线程数量上升反而导致性能下降的情况。

TLS
---

我们提供了可选的TLS配置，该配置使用mTLS双向身份验证。

集群
----

我们提供可选的集群配置，它基于raft共识算法实现，提供一致性和可用性保证。

- 警告：不支持ipv6链路本地地址
- 警告：不要将使用过的服务端加入到集群中
- 警告：不支持直接重启节点，应将节点先踢出再重新加入
- 警告：不支持域名解析
- 注意：我们与raft的不同之处请查看 `raft-paper.rst <https://github.com/imchuncai/umem-cache/tree/master/Documentation/raft-paper.rst>`_
- 注意：所有集群中的机器应该使用相同的THREAD_NR和MEM_LIMIT编译运行

任意的键和值
-----------

键和值可以是任意字节数组，除了在使用单例时键的长度需要限制在255字节以内，使用集群时键的长度需要限制在247字节以内。

运行要求
=======

- 64位linux
- linux 3.15或更新(未验证)
- 如果tls使能，要求linux 4.17或更新(未验证)
- 如果tls使能，要求启用ktls

编译
====

- 要求安装GCC
- 如果tls使能，要求安装gnutls 3.5.6或更新
- 如果要执行make check，要求安装Go

::

	cd umem-cache
	make RAFT=0 TLS=0 THREAD_NR=4 MAX_CONN=512 MEM_LIMIT=104857600 TCP_TIMEOUT=3000
	make check RAFT=0 TLS=0
	./umem-cache 10047

测试
====

- 功能测试： `umem-cache-client-Go <https://github.com/imchuncai/umem-cache-client-Go>`_
- 基准测试： `umem-cache-benchmark <https://github.com/imchuncai/umem-cache-benchmark>`_
- 集群基准测试：计划推迟到2027年

工具
====

`umem-cache-toy <https://github.com/imchuncai/umem-cache-toy>`_
---------------------------------------------------------------

一个用于体验Umem-cache的简易命令行工具。

`umem-cache-ctl <https://github.com/imchuncai/umem-cache-ctl>`_
---------------------------------------------------------------

用于管理和操作Umem-cache的命令行工具。

客户端协议
=========

- 除非另有规定，否则该协议为小端字节序
- 客户端应使用基于ipv6的tcp连接到服务器

CONNECT
-------
::

	[             OUT              ] [ IN  ]
	[command] [reserved] [thread-id] [error]
	[   1   ] [   3    ] [    4    ] [  1  ]

	注意：[command]为0
	注意：[error]总是0

CONFIG
------
::

	[  OUT  ] [                     IN                      ]
	[command] [version] [mem-limit] [thread-nr] [tcp-timeout]
	[   1   ] [   8   ] [    8    ] [    4    ] [     4     ]

	[                        IN                         ]
	[max-conn] [raft] [joined-cluster] [admin] [reserved]
	[   4    ] [ 1  ] [      1       ] [  1  ] [   1    ]

	注意：[command]为1

TLS_REINIT
----------
::

	[  OUT  ] [ IN  ]
	[command] [error]
	[   1   ] [  1  ]


	注意：[command]为2

客户端协议 (编译参数包含RAFT)
=========================

- 除非另有规定，否则该协议为小端字节序
- 客户端应使用基于ipv6的tcp连接到服务器
- 如果协议标签包含(ADMIN)，客户端应使用管理员端口（运行端口号 + 1）
- command编码请查看 `service_proto.h <https://github.com/imchuncai/umem-cache/tree/master/service_proto.h>`_
- 缓存工作流请查看 `consistency.rst <https://github.com/imchuncai/umem-cache/tree/master/Documentation/translations/zh_CN/consistency.rst>`_

CONNECT
-------
::

	[             OUT              ] [ IN  ]
	[command] [reserved] [thread-id] [error]
	[   1   ] [   3    ] [    4    ] [  1  ]

	注意：[error]总是0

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

	注意：[error]总是0

=MACHINE=
---------
::

	[sin6-address] [sin6-port] [reserved] [order] [id] [stability] [version]
	[     16     ] [    2    ] [   2    ] [  4  ] [8 ] [    8    ] [   8   ]

	警告：sin6-port使用网络字节序，也就是大端序
	注意：[stability]的值越小表示机器越稳定
	注意：((stability & 1) == 1)表示机器是可用状态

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

	警告：集群初始化时，请确保请求发送至的是第一台机器
	警告：对于新增的机器，建议先确认它们尚未获知主节点的信息
	警告：非新增的机器，其数据应与CLUSTER响应中的数据保持一致
	注意：[error]总是0, 客户端需要检查集群是否确实变更
	注意：n要求为2的幂次并且最小为4
	注意：不允许使用重复的机器
	注意：集群调整时，不允许发生变更的成员超过半数
	注意：集群扩容只允许扩充一倍的成员
	注意：集群缩容只允许减少一半的成员

LEADER
------
::

	[  OUT  ] [                    IN                     ]
	[command] [sin6-address] [sin6-port] [error] [reserved]
	[   1   ] [     16     ] [    2    ] [  1  ] [   1    ]

	警告：sin6-port使用网络字节序，也就是大端序
	注意：[error]0表示成功, 1表示没有领导者信息

CLUSTER
-------
::

	[  OUT  ] [                           IN                            ]
	[command] [type] [reserved] [machines-size] [version] [  machines   ]
	[   1   ] [ 1  ] [   7    ] [      8      ] [   8   ] [=MACHINE= * n]

	注意：集群类型请查看 `log.h <https://github.com/imchuncai/umem-cache/tree/master/log.h>`_

=APPROVAL=
----------
::

	[           IN           ]
	[version] [approval-count]
	[   8   ] [      8       ]

AUTHORITY
---------
::

	                       [ ASYNC  ] [  ASYNC   ]
	[  OUT  ]              [  OUT   ]
	[command] [=APPROVAL=] [reserved] [=APPROVAL=]
	[   1   ]              [   1    ]

缓存协议
=======

连接到目标线程后，使用以下协议与线程进行交互。

- 除非另有规定，否则该协议为小端字节序
- command编码请查看 `conn.h <https://github.com/imchuncai/umem-cache/tree/master/conn.h>`_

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

	注意：[error]总是0

CMD-STATS
---------
::

	        [                            IN                             ]
	[=CMD=] [nanoseconds] [connects] [disconnects] [hits] [misses] [dels]
	        [     8     ] [   8    ] [     8     ] [ 8  ] [  8   ] [ 8  ]

===========  ===================
名称          描述
===========  ===================
nanoseconds  服务器启动至今的纳秒数
connects     已接受的连接数
disconnects  已断开的连接数
hits         命中数
misses       未命中数
dels         删除请求数
===========  ===================


键分发
=====

我们采用客户端hash来分发键。

客户端应该使用MurmurHash3_x64_128散列函数，种子设置为74,并且以小端序处理输入数据。
然后使用前64位散列结果来分发键到指定线程，分发使用的算法为
`Lemire's reduction method <https://lemire.me/blog/2016/06/27/a-fast-alternative-to-the-modulo-reduction>`_ .

集群成员分发
----------

键在集群中与在单例中有所不同，在集群中它多一个8字节的版本号前缀，这个版本号为小端序编码。
这个版本号不要传给散列函数。

客户端应该使用MurmurHash3_x64_128散列函数，种子设置为74,并且以小端序处理输入数据。
然后使用后64位散列结果来分发键到指定成员，分发使用的算法为位取模散列。
键的版本号为该成员的版本号，如果该成员被标记为不可用，这个键应该被分发到下一个可用的成员上，
同时键的版本号保持不变。所有成员应该被视为呈环形排列。

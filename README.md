# news_rdd

## 概要

NWS-1750 や NWS-3470 などの SONY NEWS WORKSTATION の
PROM ルーチンがサポートする `rd` (remote disk) プロトコルを使った
ネットワークブートをサポートするための疑似サーバープログラムです。

## 使い方

```sh
news_rdd -s server-ip [-u unit] disk.img
```

## オプション

| オプション        | 内容 |
|-------------------|------|
| `-s server-ip`    | NEWSクライアントが接続されているサーバーのネットワークのIPアドレスを指定します |
| `-u unit`         | `rd` の unit 番号を指定します。通常指定する必要はありません。 |

## 引数

- `disk.img`  : remote disk プロトコルで提供するディスクイメージファイル

## 例

```sh
news_rdd -s 192.168.20.1 NetBSD-11.0-news68k-rdboot.img
```

サーバー側 192.168.20.1 のアドレスの RPCポートを監視して
unit 0 の `rd` リクエストに対して NetBSD-11.0-news68k-rdboot.img の
内容を返します。

## ビルド方法

```sh
make
```

標準的な RPC アクセスのみなのでライブラリ等は必要ないと思います。

## NEWS ネットワークブート設定

### (1) `rarpd(8)` 設定

[Setting up the rarpd server, Diskless NetBSD HOW-TO](https://www.netbsd.org/docs/network/netboot/rarp.html)
の説明を見て、起動させたい NEWS クライアントの IPv4 アドレスを
`rarpd(8)` デーモンが応答できるようにして `rarpd(8)` を起動しておきます。

### (2) インストールカーネル入り remote disk イメージ作成

現状では NetBSD リリースバイナリに remote disk インストール用のイメージはないので
以下の手順で作成してください。

NetBSD 以外を使う場合は `ftp(1)` の代わりに `wget(1)` などを使用し、
`installboot(8)` については
[NetBSD guide の Crosscompiling NetBSD with build.sh 章](https://www.netbsd.org/docs/guide/en/chap-build.html)
を参考に手元の環境用にビルドするか、
[netbsd-luna68k-cross](https://github.com/tsutsui/netbsd-luna68k-cross) などの
クロスビルドツール作成手順を使って用意してください。

```sh
ftp https://cdn.netbsd.org/pub/NetBSD/NetBSD-11.0/news68k/binary/kernel/netbsd-INSTALL.gz
mv netbsd-INSTALL.gz netbsd
ftp https://cdn.netbsd.org/pub/NetBSD/NetBSD-11.0/news68k/binary/sets/base.tgz
tar -xpf base.tgz ./usr/mdec
sh mkrdbootimg.sh
```

`mkrdbootimg.sh` はこのリポジトリに付属しているものです。

### (3) サーバー側で `news_rdd` を起動

サーバー側で以下で `news_rdd` を起動します。

```sh
./news_rdd -s 192.168.20.1 NetBSD-11.0-news68k-rdboot.img
```

### (4) NEWS 側で `rd` を使用して起動

クライアント側の NEWS で `bo rd` コマンドでブートします。

```
NEWS> bo rd
```

`rarpd(8)` 設定も含めてうまく行けば以下のように進行するはずです。

NEWS側

```
Testing memories................ done.
16M bytes available.

SONY NET WORK STATION MC68030 Monitor Release 1.1B
Model NWS-1750, Machine ID #10xxx, Ethernet address 08:00:46:xx:xx:xx

NEWS> bo rd
NetBSD/news68k Primary Boot
NetBSD/news68k Secondary Boot, Revision 1.8 (Thu Jul 30 15:23:12 UTC 2026) (from NetBSD 11.0)
Booting rd(0,0,0)
3304100+62620=0x336264

[   1.0000000] Copyright (c) 1996, 1997, 1998, 1999, 2000, 2001, 2002, 2003,
[   1.0000000]     2004, 2005, 2006, 2007, 2008, 2009, 2010, 2011, 2012, 2013,
[   1.0000000]     2014, 2015, 2016, 2017, 2018, 2019, 2020, 2021, 2022, 2023,
[   1.0000000]     2024, 2025, 2026
[   1.0000000]     The NetBSD Foundation, Inc.  All rights reserved.
[   1.0000000] Copyright (c) 1982, 1986, 1989, 1991, 1993
[   1.0000000]     The Regents of the University of California.  All rights reserved.

[   1.0000000] NetBSD 11.0 (INSTALL) #0: Thu Jul 30 15:23:12 UTC 2026
[   1.0000000] 	mkrepro@mkrepro.NetBSD.org:/usr/src/sys/arch/news68k/compile/INSTALL
```

サーバー側は現状ではデバッグログが垂れ流し状態になります。

```
disk image: NetBSD-11.0-news68k-rdboot.img, size=1654784 bytes
newsrd_bootd: listening SRQ on UDP 3073, RD RPC on UDP 3072
  server_ip=192.168.20.1, rd_unit=0
SRQ: vers=1 op=1 (from 192.168.20.9:4096), shost=192.168.20.9 dhost=0.0.0.0 unit=0
SRQ_REPLY: vers=1 op=2 shost=192.168.20.1 dhost=192.168.20.9 unit=0 (sent 52 bytes)
--- received 60 bytes from 192.168.20.9:4096 ---
RPC: xid=1, msg_type=0, rpcvers=2, prog=0x20000000, vers=1, proc=1
rd_rw: clnt=192.168.20.9, flag=3, unit=0, off=0, cnt=0
sending SUCCESS REPLY for RPCRDOPEN (rd_res=1), sent 28 bytes
--- received 60 bytes from 192.168.20.9:4096 ---
RPC: xid=2, msg_type=0, rpcvers=2, prog=0x20000000, vers=1, proc=3
rd_rw: clnt=192.168.20.9, flag=0, unit=0, off=0, cnt=512
sending SUCCESS REPLY for RPCRDREAD: rd_res=512 bytes, sent 544 bytes
--- received 60 bytes from 192.168.20.9:4096 ---
RPC: xid=3, msg_type=0, rpcvers=2, prog=0x20000000, vers=1, proc=3
rd_rw: clnt=192.168.20.9, flag=0, unit=0, off=0, cnt=1024
sending SUCCESS REPLY for RPCRDREAD: rd_res=1024 bytes, sent 1056 bytes
```

## ライセンス

このソフトウェアのライセンスは `LICENSE` ファイルを参照してください。
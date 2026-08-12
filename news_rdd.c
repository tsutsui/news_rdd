/*-
 * Copyright (c) 2026 Izumi Tsutsui.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Sony NEWS-OS network boot helper using rd (remote disk) protocol:
 *
 *  - SRQ reply server on UDP port 3073
 *  - RD RPC OPEN/READ server on UDP port 3072
 */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include <netinet/in.h>
#include <arpa/inet.h>

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * SRQ (Server ReQuest?) RPC structures and definitions
 */

#define SRQ_PORT        3073

/* Packet structure:
 *    52byte header:
 *      srq_vers (4 bytes)
 *      srq_op (4 bytes)
 *      srq_shost(4 bytes)
 *      srq_dhost(4 bytes)
 *      srq_unit(4 bytes)
 *      srq_pad(16)
 *      srq_name[32]
 *
 *    Response is prepared as the following:
 *      srq_vers = 1
 *      srq_op   = 2 (SRQ_REPLY)
 *      srq_shost = server IP (specified by -s option)
 *      srq_dhost = client IP (host that sent SRQ request)
 *      srq_unit  = specified by -u option
 */
#define SRQ_WIRE_SIZE	52

#define SRQ_VERSION	1U

#define SRQ_OP_CALL	1U
#define SRQ_OP_REPLY	2U

/*
 * RD (Remote Disk) RPC structures and definitions
 */

#define RD_RPC_PORT	3072

/* Specification:
 *    RPCv2 / UDP:
 *      prog = 0x20000000, vers = 1
 *      proc 1 = RPCRDOPEN
 *      proc 3 = RPCRDREAD
 *
 *    Packet strcture:
 *      0: xid
 *      4: msg_type (0 = CALL)
 *      8: rpcvers  (2)
 *     12: prog     (0x20000000)
 *     16: vers     (1)
 *     20: proc     (1=OPEN,3=READ)
 *     24: cred_flavor (0)
 *     28: cred_len    (0)
 *     32: verf_flavor (0)
 *     36: verf_len    (0)
 *     40: rw_clnt (client IP)
 *     44: rw_flag
 *     48: rw_unit
 *     52: rw_off
 *     56: rw_cnt
 *
 *    Common REPLY header:
 *      0: xid
 *      4: msg_type = 1 (REPLY)
 *      8: reply_stat = 0 (MSG_ACCEPTED)
 *     12: verf_flavor = 0
 *     16: verf_len = 0
 *     20: accept_stat = 0 (SUCCESS)
 *
 *    OPEN(REPLY):
 *      24: rd_res = 1
 *      => total 28byte
 *
 *    READ(REPLY):
 *      24: rd_res  (= number of read bytes)
 *      28: opaque_len (= same as rd_res)
 *      32..: data
 *      => 24 + 4 + 4 + rd_res = 32 + rd_res byte
 */
#define RD_WIRE_SIZE	60

#define RD_PROG		0x20000000U
#define RD_VERS		1U

#define RPCRDOPEN	1U
#define RPCRDCLOSE	2U
#define RPCRDREAD	3U
#define RPCRDWRITE	4U

#define RD_RES_OK	1U

#define MAX_UDP_SIZE	2048
#define MAX_RD_DATA	8192	/* maximum length for READ op */

/* End of protocol descriptions */

/* for usage() */
#define PROGNAME	"news_rdd"
static const char *progname = NULL;

/* for main loop using select(2) polling */
static volatile sig_atomic_t stop_flag = 0;

static void
on_sigint(int signo)
{

	(void)signo;
	stop_flag = 1;
}

/*
 * utility functions
 */

/* equivalent of NetBSD's be32dec(9) */
static uint32_t
get32(const uint8_t *p)
{

	return ((uint32_t)p[0] << 24) |
	       ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] <<  8) |
	       ((uint32_t)p[3]      );
}

/* equivalent of NetBSD's be32enc(9) */
static void
put32(uint8_t *p, uint32_t v)
{

	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >>  8);
	p[3] = (uint8_t)(v      );
}

/* equivalent of NetBSD's errx(3) without status */
static void
die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(EXIT_FAILURE);
}

/*
 * Parse received SRQ packet and send reply packet
 */
static void
handle_srq_packet(int sockfd, const struct in_addr *srv_addr, uint32_t rd_unit)
{
	ssize_t received, sent;
	uint8_t buf[SRQ_WIRE_SIZE];
	uint8_t reply[SRQ_WIRE_SIZE];
	struct sockaddr_in from;
	socklen_t fromlen = sizeof(from);
	uint32_t srq_vers, srq_op, unit;
	struct in_addr cli_ip, dst_ip;
	char cli_ip_str[INET_ADDRSTRLEN];
	char dst_ip_str[INET_ADDRSTRLEN];
	char srv_ip_str[INET_ADDRSTRLEN];

	received = recvfrom(sockfd, buf, sizeof(buf), 0,
            (struct sockaddr *)&from, &fromlen);
	if (received < 0) {
		perror("recvfrom(SRQ)");
		return;
	}

	if (received != SRQ_WIRE_SIZE) {
		fprintf(stderr,
		    "SRQ: unexpected size %zd (expected %d), ignoring\n",
		    received, SRQ_WIRE_SIZE);
		return;
	}

	/* parse and check received data */
	srq_vers = get32(buf + 0);
	srq_op   = get32(buf + 4);

	memcpy(&cli_ip.s_addr, buf +  8, 4);	/* srq_shost */
	memcpy(&dst_ip.s_addr, buf + 12, 4);	/* srq_dhost */

	unit = get32(buf + 16);	/* srq_unit */

	inet_ntop(AF_INET, &cli_ip, cli_ip_str, sizeof(cli_ip_str));
	inet_ntop(AF_INET, &dst_ip, dst_ip_str, sizeof(dst_ip_str));

	fprintf(stderr,
	    "SRQ: vers=%u op=%u (from %s:%d), shost=%s dhost=%s unit=%u\n",
	    srq_vers, srq_op,
	    inet_ntoa(from.sin_addr), ntohs(from.sin_port),
	    cli_ip_str, dst_ip_str, unit);

	if (srq_vers != SRQ_VERSION) {
		fprintf(stderr, "SRQ: vers != %u, ignoring\n",
		    SRQ_VERSION);
		return;
	}

	if (srq_op != SRQ_OP_CALL) {
		fprintf(stderr, "SRQ: op != CALL (%u), ignoring\n",
		    srq_op);
		return;
	}

	if (unit != rd_unit) {
		fprintf(stderr, "SRQ: unit != %u (%u), ignoring\n",
		    rd_unit, unit);
		return;
	}

	/* prepare a response packet */
	memcpy(reply, buf, SRQ_WIRE_SIZE);

	/* srq_vers = 1 */
	put32(reply + 0, SRQ_VERSION);

	/* srq_op = SRQ_REPLY(2) */
	put32(reply + 4, SRQ_OP_REPLY);

	/* srq_shost = server IP */
	memcpy(reply + 8, &srv_addr->s_addr, 4);

	/* srq_dhost = client IP (host that sent request) */
	memcpy(reply + 12, &from.sin_addr.s_addr, 4);

	/* srq_unit = unit number specified by -u */
	put32(reply + 16, rd_unit);

	/* leave srq_name[32] (probably unused on netboot) */

	sent = sendto(sockfd, reply, sizeof(reply), 0,
            (struct sockaddr *)&from, fromlen);
	if (sent < 0) {
		perror("sendto(SRQ_REPLY)");
		return;
	}

	inet_ntop(AF_INET, srv_addr, srv_ip_str, sizeof(srv_ip_str));
	fprintf(stderr,
	    "SRQ_REPLY: vers=1 op=%u shost=%s dhost=%s unit=%d"
            " (sent %zd bytes)\n",
	    SRQ_OP_REPLY, srv_ip_str, cli_ip_str, rd_unit,
	    sent);
}

/*
 * logging helper for RD RPC
 */
static void
log_rd_call(const uint8_t *buf, ssize_t len, const struct sockaddr_in *from)
{
	uint32_t xid, msg_type, rpcvers, prog, vers, proc;
	uint32_t flag, unit, off, cnt;
	struct in_addr clnt_addr;
	char clnt_str[INET_ADDRSTRLEN];

	if (len < RD_WIRE_SIZE) {
		fprintf(stderr, "RPC: packet too short (%zd)\n", len);
		return;
	}

	xid       = get32(buf +  0);
	msg_type  = get32(buf +  4);
	rpcvers   = get32(buf +  8);
	prog      = get32(buf + 12);
	vers      = get32(buf + 16);
	proc      = get32(buf + 20);

	memcpy(&clnt_addr.s_addr, buf + 40, 4);	/* rw_clnt */
	flag      = get32(buf + 44);
	unit      = get32(buf + 48);
	off       = get32(buf + 52);
	cnt       = get32(buf + 56);

	inet_ntop(AF_INET, &clnt_addr, clnt_str, sizeof(clnt_str));

	fprintf(stderr,
	    "--- received %zd bytes from %s:%d ---\n",
	    len, inet_ntoa(from->sin_addr), ntohs(from->sin_port));
	fprintf(stderr,
	    "RPC: xid=%u, msg_type=%u, rpcvers=%u,"
            " prog=0x%08x, vers=%u, proc=%u\n",
	    xid, msg_type, rpcvers,
	    prog, vers, proc);
	fprintf(stderr,
	    "rd_rw: clnt=%s, flag=%u, unit=%u, off=%u, cnt=%u\n",
	    clnt_str, flag, unit, off, cnt);
}

/*
 * Prepare and send SUCCESS REPLY for RD OPEN (proc=1)
 */
static void
send_rd_open_reply(int sockfd, const struct sockaddr_in *to, uint32_t xid)
{
	uint8_t reply[28]; /* 24 bytes header + 4 bytes rd_res */
	ssize_t sent;

	/* common RPC reply header */
	put32(reply +  0, xid);		/* xid */
	put32(reply +  4, 1);		/* msg_type = REPLY */
	put32(reply +  8, 0);		/* reply_stat = MSG_ACCEPTED */
	put32(reply + 12, 0);		/* verf_flavor = 0 */
	put32(reply + 16, 0);		/* verf_len = 0 */
	put32(reply + 20, 0);		/* accept_stat = SUCCESS */

	put32(reply + 24, RD_RES_OK);

	sent = sendto(sockfd, reply, sizeof(reply), 0,
	    (const struct sockaddr *)to, sizeof(*to));
	if (sent < 0) {
		perror("sendto(RPCRDOPEN reply)");
		return;
	}

	fprintf(stderr,
	    "sending SUCCESS REPLY for RPCRDOPEN (rd_res=1), sent %zd bytes\n",
	    sent);
}

/*
 * Prepare and send SUCCESS REPLY for RD READ (proc=3)
 *  return data from disk_base/disk_size at rw_off/rw_cnt
 */
static void
send_rd_read_reply(int sockfd, const struct sockaddr_in *to,
    uint32_t xid, const uint8_t *disk_base, size_t disk_size,
    uint32_t rw_off, uint32_t rw_cnt)
{
	uint8_t header[32]; /* 24 bytes header + 4 rd_res + 4 len */
	size_t rd_res = rw_cnt;
	struct iovec iov[2];
	struct msghdr msg;
	ssize_t sent;

	if ((size_t)rw_off >= disk_size) {
		fprintf(stderr,
		    "warning: requested offset (%u) >= disk size (%d)\n",
		    rw_off, (int)disk_size);
		rd_res = 0;
	} else {
		size_t max_avail = disk_size - rw_off;
		if (rd_res > max_avail)
			rd_res = max_avail;
		if (rd_res > MAX_RD_DATA)
			rd_res = MAX_RD_DATA;
	}

	/* common RPC reply header */
	put32(header +  0, xid);	/* xid */
	put32(header +  4, 1);		/* msg_type = REPLY */
	put32(header +  8, 0);		/* reply_stat = MSG_ACCEPTED */
	put32(header + 12, 0);		/* verf_flavor = 0 */
	put32(header + 16, 0);		/* verf_len = 0 */
	put32(header + 20, 0);		/* accept_stat = SUCCESS */

	put32(header + 24, (uint32_t)rd_res);	/* rd_res */
	put32(header + 28, (uint32_t)rd_res);	/* opaque_len */

	memset(&msg, 0, sizeof(msg));
	msg.msg_name = (void *)to;
	msg.msg_namelen = sizeof(*to);

	iov[0].iov_base = header;
	iov[0].iov_len  = sizeof(header);

	if (rd_res > 0) {
		iov[1].iov_base = (void *)(disk_base + rw_off);
		iov[1].iov_len  = rd_res;
		msg.msg_iov = iov;
		msg.msg_iovlen = 2;
	} else {
		msg.msg_iov = iov;
		msg.msg_iovlen = 1;
	}

	sent = sendmsg(sockfd, &msg, 0);
	if (sent < 0) {
		perror("sendmsg(RPCRDREAD reply)");
		return;
	}

	fprintf(stderr,
	    "sending SUCCESS REPLY for RPCRDREAD: rd_res=%zu bytes,"
	    " sent %zd bytes\n",
	    rd_res, sent);
}

/*
 * handle one RD and RPC packet
 */
static void
handle_rd_rpc_packet(int sockfd, const uint8_t *disk_base, size_t disk_size)
{
	uint8_t buf[MAX_UDP_SIZE];
	struct sockaddr_in from;
	socklen_t fromlen = sizeof(from);
	ssize_t received;
	uint32_t xid, msg_type, rpcvers, prog, vers, proc;
	uint32_t rw_clnt, rw_flag, rw_unit, rw_off, rw_cnt;

	received = recvfrom(sockfd, buf, sizeof(buf), 0,
	    (struct sockaddr *)&from, &fromlen);
	if (received < 0) {
		perror("recvfrom(RD RPC)");
		return;
	}
	if (received < RD_WIRE_SIZE) {
		fprintf(stderr, "RD RPC: packet too short (%zd), ignoring\n",
		    received);
		return;
	}

	log_rd_call(buf, received, &from);

	xid      = get32(buf +  0);
	msg_type = get32(buf +  4);
	rpcvers  = get32(buf +  8);
	prog     = get32(buf + 12);
	vers     = get32(buf + 16);
	proc     = get32(buf + 20);

	if (msg_type != 0 || rpcvers != 2 ||
	    prog != RD_PROG || vers != RD_VERS) {
		fprintf(stderr,
		    "RD RPC: unexpected header"
		    " (type=%u rpcvers=%u prog=0x%08x vers=%u), ignoring\n",
		    msg_type, rpcvers, prog, vers);
		return;
	}

	rw_clnt = get32(buf + 40);
	rw_flag = get32(buf + 44);
	rw_unit = get32(buf + 48);
	rw_off  = get32(buf + 52);
	rw_cnt  = get32(buf + 56);

	(void)rw_clnt;	/* currently unused except logging */
	(void)rw_flag;
	(void)rw_unit;

	switch (proc) {
	case RPCRDOPEN:
		send_rd_open_reply(sockfd, &from, xid);
		break;
	case RPCRDREAD:
		send_rd_read_reply(sockfd, &from, xid, disk_base, disk_size,
                    rw_off, rw_cnt);
		break;
	default:
		fprintf(stderr, "RD RPC: unsupported proc=%u\n", proc);
		break;
	}
}

static void
usage(void)
{
	fprintf(stderr,
	    "Usage: %s -s <server-ip> [-u unit] disk.img\n"
	    "  -s server-ip : server's IP for srq_shost in SRQ_REPLY\n"
	    "  -u unit      : rd unit number (default: 0)\n",
	    progname != NULL ? progname : PROGNAME);
	exit(EXIT_FAILURE);
}

/*
 * initialize and main loop
 */
int
main(int argc, char **argv)
{
	char *progpath;
	int ch;
	const char *server_ip_str = NULL;
	uint32_t rd_unit = 0;
	const char *img_path;
	int fd;
	struct stat st;
	size_t disk_size;
	uint8_t *disk_base;
	int srq_sock, rd_sock, on;
	struct sockaddr_in sin;

	progpath = strdup(argv[0]);
	progname = basename(progpath);

	while ((ch = getopt(argc, argv, "s:u:")) != -1) {
		switch (ch) {
		case 's':
			server_ip_str = optarg;
			break;
		case 'u':
			rd_unit = (uint32_t)atoi(optarg);
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	if (server_ip_str == NULL || argc != 1) {
		usage();
	}

	img_path = argv[0];

	/* convert server IP to in_addr */
	struct in_addr srv_addr;
	if (inet_aton(server_ip_str, &srv_addr) == 0) {
		die("invalid server ip: %s", server_ip_str);
	}

	/* open + mmap(PROT_READ) disk image */
	fd = open(img_path, O_RDONLY);
	if (fd < 0) {
		perror("open(disk image)");
		exit(EXIT_FAILURE);
	}

	if (fstat(fd, &st) < 0) {
		perror("fstat(disk image)");
		exit(EXIT_FAILURE);
	}
	if (!S_ISREG(st.st_mode)) {
		die("disk image is not a regular file");
	}

	disk_size = (size_t)st.st_size;
	disk_base = mmap(NULL, disk_size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (disk_base == MAP_FAILED) {
		perror("mmap(disk image)");
		exit(EXIT_FAILURE);
	}
	close(fd);

	fprintf(stderr, "disk image: %s, size=%zu bytes\n",
	    img_path, disk_size);

	/* create UDP sockets for SRQ / RD RPC */
	srq_sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (srq_sock < 0) {
		perror("socket(SRQ)");
		exit(EXIT_FAILURE);
	}
	rd_sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (rd_sock < 0) {
		perror("socket(RD)");
		exit(EXIT_FAILURE);
	}

	on = 1;
	if (setsockopt(srq_sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0)
		perror("setsockopt(SRQ,SO_REUSEADDR)");
	if (setsockopt(rd_sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0)
		perror("setsockopt(RD,SO_REUSEADDR)");

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port = htons(SRQ_PORT);
	if (bind(srq_sock, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		perror("bind(SRQ)");
		exit(EXIT_FAILURE);
	}

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port = htons(RD_RPC_PORT);
	if (bind(rd_sock, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		perror("bind(RD)");
		exit(EXIT_FAILURE);
	}

	fprintf(stderr,
	    "newsrd_bootd: listening SRQ on UDP %d, RD RPC on UDP %d\n",
	    SRQ_PORT, RD_RPC_PORT);
	fprintf(stderr,
	    "  server_ip=%s, rd_unit=%d\n",
	    server_ip_str, rd_unit);

	signal(SIGINT, on_sigint);
	signal(SIGTERM, on_sigint);

	/* main loop: multiplex SRQ and RD RPC using select() */
	while (stop_flag == 0) {
		int maxfd, rv;
		fd_set rfds;

		FD_ZERO(&rfds);
		FD_SET(srq_sock, &rfds);
		FD_SET(rd_sock, &rfds);
		maxfd = (srq_sock > rd_sock) ? srq_sock : rd_sock;

		rv = select(maxfd + 1, &rfds, NULL, NULL, NULL);
		if (rv < 0) {
			if (errno == EINTR)
				continue;
			perror("select");
			break;
		}

		if (FD_ISSET(srq_sock, &rfds)) {
			handle_srq_packet(srq_sock, &srv_addr, rd_unit);
		}
		if (FD_ISSET(rd_sock, &rfds)) {
			handle_rd_rpc_packet(rd_sock, disk_base, disk_size);
		}
	}

	fprintf(stderr, "shutting down...\n");
	munmap(disk_base, disk_size);
	close(srq_sock);
	close(rd_sock);
	free(progpath);
	exit(EXIT_SUCCESS);
}

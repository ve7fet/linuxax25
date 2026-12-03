#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <syslog.h>

#include <config.h>

#include <sys/types.h>
#include <sys/ioctl.h>

#include <sys/socket.h>
#include <net/if.h>

#include <netax25/ax25.h>
#include <netrom/netrom.h>
#include <netrose/rose.h>

#include <netax25/axlib.h>
#include <netax25/axconfig.h>
#include <netax25/nrconfig.h>

#include "../pathnames.h"
#include "netromd.h"

/*
 * Put an alias in its 6-byte field of a NODES broadcast, padded with
 * spaces. An alias longer than 6 characters (nrports does not limit it)
 * is cut instead of overflowing the message.
 */
static void put_alias(char *field, const char *alias)
{
	size_t n = (alias != NULL) ? strlen(alias) : 0;

	if (n > MNEMONIC_LEN)
		n = MNEMONIC_LEN;
	memset(field, ' ', MNEMONIC_LEN);
	if (n > 0)
		memcpy(field, alias, n);
}

static int build_header(char *message)
{
	message[0] = (char) NODES_SIG;

	put_alias(message + 1, nr_config_get_alias(NULL));

	return 7;
}

/*
 * Largest NODES frame we may send on a port.  The kernel refuses an AX.25
 * datagram bigger than the device MTU (EMSGSIZE), and kissattach sets the
 * MTU from the axports paclen, so a port with a paclen below 238 would
 * lose part of every broadcast.  Use the device MTU, or the axports paclen
 * if the MTU cannot be read, and never more than NODES_PACLEN.
 */
static int nodes_paclen(int s, int port)
{
	struct ifreq ifr;
	int paclen = 0;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, port_list[port].device, sizeof(ifr.ifr_name) - 1);

	if (ioctl(s, SIOCGIFMTU, &ifr) == 0)
		paclen = ifr.ifr_mtu;
	else
		paclen = ax25_config_get_paclen(port_list[port].port);

	if (paclen <= 0 || paclen > NODES_PACLEN)
		paclen = NODES_PACLEN;

	return paclen;
}

static void build_mine(int s, struct full_sockaddr_ax25 *dest, int dlen, int localval, int pause)
{
	char message[NODES_PACLEN];
	char buffer[255], *port, *p;
	FILE *fp;
	int len;

	len = build_header(message);

	fp = fopen(CONF_NRPORTS_FILE, "r");
	if (fp == NULL) {
		if (logging)
			syslog(LOG_ERR, "netromt: cannot open nrports file\n");
		return;
	}

	while (fgets(buffer, 255, fp) != NULL) {
		p = strchr(buffer, '\n');
		if (p != NULL)
			*p = '\0';

		if (strlen(buffer) == 0 || buffer[0] == '#')
			continue;

		port = strtok(buffer, " \t");

		if (nr_config_get_addr(port) == NULL)
			continue;

		if (strcmp(nr_config_get_addr(port), nr_config_get_addr(NULL)) == 0)
			continue;

		/* One broadcast frame: no room for more local ports */
		if (len + ROUTE_LEN > NODES_PACLEN) {
			if (logging)
				syslog(LOG_ERR, "netromt: too many ports in nrports, %s and the next ones not announced\n", port);
			break;
		}

		if (ax25_aton_entry(nr_config_get_addr(port), message + len) == -1) {
			if (logging)
				syslog(LOG_ERR, "netromt: invalid callsign in nrports\n");
			fclose(fp);
			return;
		}
		len += CALLSIGN_LEN;

		put_alias(message + len, nr_config_get_alias(port));
		len += MNEMONIC_LEN;

		ax25_aton_entry(nr_config_get_addr(NULL), message + len);
		len += CALLSIGN_LEN;

		message[len] = localval;
		len += QUALITY_LEN;
	}

	fclose(fp);

	if (sendto(s, message, len, 0, (struct sockaddr *)dest, dlen) == -1) {
		if (logging)
			syslog(LOG_ERR, "netromt: sendto: %m");
	}

	sleep(pause);
}

static void build_others(int s, int min_obs, struct full_sockaddr_ax25 *dest, int dlen, int port, int pause)
{
	char message[300];
	FILE *fpnodes, *fpneigh;
	char nodes_buffer[256];
	char neigh_buffer[256];
	char *callsign, *mnemonic, *neighbour, *f_qual, *f_obs, *f_neigh, *p;
	int  quality, neigh_no, obs_count;
	int  olen, len;
	int  paclen = nodes_paclen(s, port);

	/* Not even room for one entry after the header */
	if (paclen < 7 + ROUTE_LEN) {
		if (logging)
			syslog(LOG_ERR, "netromt: port %s: paclen %d too small for a NODES broadcast\n", port_list[port].port, paclen);
		return;
	}

	fpnodes = fopen(PROC_NR_NODES_FILE, "r");
	if (fpnodes == NULL) {
		if (logging)
			syslog(LOG_ERR, "netromt: cannot open %s\n", PROC_NR_NODES_FILE);
		return;
	}

	fpneigh = fopen(PROC_NR_NEIGH_FILE, "r");
	if (fpneigh == NULL) {
		if (logging)
			syslog(LOG_ERR, "netromt: cannot open %s\n", PROC_NR_NEIGH_FILE);
		fclose(fpnodes);
		return;
	}

	/*
	 * Read whole lines, and skip any line of nr_nodes or nr_neigh that
	 * does not have all the fields we need instead of passing NULL to
	 * atoi() (a line of nr_neigh grows with the digipeaters).
	 */
	if (fgets(nodes_buffer, sizeof(nodes_buffer), fpnodes) == NULL)
		nodes_buffer[0] = '\0';	/* header */

	do {
		len = olen = build_header(message);

		while (fgets(nodes_buffer, sizeof(nodes_buffer), fpnodes) != NULL) {
			callsign  = strtok(nodes_buffer, " ");
			mnemonic  = strtok(NULL, " ");
			strtok(NULL, " ");	/* skip which field */
			strtok(NULL, " ");	/* skip number field */
			f_qual    = strtok(NULL, " ");
			f_obs     = strtok(NULL, " ");
			f_neigh   = strtok(NULL, " ");
			if (f_neigh == NULL)	/* also callsign ... f_obs */
				continue;
			quality   = atoi(f_qual);
			obs_count = atoi(f_obs);
			neigh_no  = atoi(f_neigh);
			neighbour = NULL;

			if (obs_count < min_obs || quality == 0) continue;

			/* "Blank" mnemonic */
			if (strcmp(mnemonic, "*") == 0)
				mnemonic = "";

			fseek(fpneigh, 0L, SEEK_SET);

			if (fgets(neigh_buffer, sizeof(neigh_buffer), fpneigh) == NULL)
				neigh_buffer[0] = '\0';	/* header */

			while (fgets(neigh_buffer, sizeof(neigh_buffer), fpneigh) != NULL) {
				p = strtok(neigh_buffer, " ");
				if (p != NULL && atoi(p) == neigh_no) {
					neighbour = strtok(NULL, " ");
					break;
				}
			}

			if (neighbour == NULL) {
				if (logging)
					syslog(LOG_ERR, "netromt: corruption in nodes/neighbour matching\n");
				continue;
			}

			if (ax25_aton_entry(callsign, message + len) == -1) {
				if (logging)
					syslog(LOG_ERR, "netromt: invalid callsign '%s' in "PROC_NR_NODES_FILE"\n", callsign);
				continue;
			}
			len += CALLSIGN_LEN;

			put_alias(message + len, mnemonic);
			len += MNEMONIC_LEN;

			if (ax25_aton_entry(neighbour, message + len) == -1) {
				if (logging)
					syslog(LOG_ERR, "netromt: invalid callsign '%s' in "PROC_NR_NEIGH_FILE"\n", neighbour);
				len -= (CALLSIGN_LEN + MNEMONIC_LEN);
				continue;
			}
			len += CALLSIGN_LEN;

			message[len] = quality;
			len += QUALITY_LEN;

			/* No room for another entry? */
			if (len + ROUTE_LEN > paclen)
				break;
		}

		/* Only send it if there is more that just the header */
		if (len > olen) {
			if (sendto(s, message, len, 0, (struct sockaddr *)dest, dlen) == -1) {
				if (logging)
					syslog(LOG_ERR, "netromt: sendto: %m");
			}

			sleep(pause);
		}

	/* If the packet was not full then we are done */
	} while (len + ROUTE_LEN > paclen);

	fclose(fpnodes);
	fclose(fpneigh);
}

void transmit_nodes(int localval, int pause)
{
	struct full_sockaddr_ax25 dest;
	struct full_sockaddr_ax25 src;
	int s, dlen, slen;
	char path[25], *addr;
	int i;

	switch (fork()) {
	case 0:
		break;
	case -1:
		if (logging)
			syslog(LOG_ERR, "netromt: fork: %m\n");
		return;
	default:
		return;
	}

	dlen = ax25_aton("NODES", &dest);

	for (i = 0; i < port_count; i++) {

		addr = ax25_config_get_addr(port_list[i].port);

		if (addr == NULL) continue;

		if (debug && logging)
			syslog(LOG_DEBUG, "transmitting NODES broadcast on port %s\n", port_list[i].port);

		sprintf(path, "%s %s", nr_config_get_addr(NULL), addr);

		ax25_aton(path, &src);
		slen = sizeof(struct full_sockaddr_ax25);

		s = socket(AF_AX25, SOCK_DGRAM, NETROM_PID);
		if (s < 0) {
			if (logging)
				syslog(LOG_ERR, "netromt: socket: %m");
			continue;
		}

		if (bind(s, (struct sockaddr *)&src, slen) == -1) {
			if (logging)
				syslog(LOG_ERR, "netromt: bind: %m");
			close(s);
			continue;
		}

		build_mine(s, &dest, dlen, localval, pause);

		if (port_list[i].verbose)
			build_others(s, port_list[i].minimum_obs, &dest, dlen, i, pause);

		close(s);
	}

	s = socket(AF_NETROM, SOCK_SEQPACKET, 0);
	if (s < 0) {
		if (logging)
			syslog(LOG_ERR, "netromt: socket: %m");
		exit(1);
	}

	if (ioctl(s, SIOCNRDECOBS, &i) == -1) {
		if (logging)
			syslog(LOG_ERR, "netromt: SIOCNRDECOBS: %m");
		exit(1);
	}

	close(s);

	exit(0);
}

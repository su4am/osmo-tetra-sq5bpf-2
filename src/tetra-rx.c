/* Test program for tetra burst synchronizer */

/* (C) 2011 by Harald Welte <laforge@gnumonks.org>
 * All Rights Reserved
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <fcntl.h>
#include <sys/stat.h>

#include <osmocom/core/utils.h>
#include <osmocom/core/talloc.h>

#include "tetra_common.h"
#include "crypto/tetra_crypto.h"
#include <phy/tetra_burst.h>
#include <phy/tetra_burst_sync.h>
#include "tetra_gsmtap.h"

#include <netinet/in.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>


void *tetra_tall_ctx;

/* the following was taken from float_to_bits.c (C) 2011 by Harald Welte <laforge@gnumonks.org> --sq5bpf */
static int process_sym_fl(float fl)
{
	int ret;

	/* very simplistic scheme */
	if (fl > 2)
		ret = 3;
	else if (fl > 0)
		ret = 1;
	else if (fl < -2)
		ret = -3;
	else
		ret = -1;

	return ret;
}

static void sym_int2bits(int sym, uint8_t *ret0,uint8_t *ret1)
{
	switch (sym) {
		case -3:
			*ret0 = 1;
			*ret1 = 1;
			break;
		case 1:
			*ret0 = 0;
			*ret1 = 0;
			break;
			//case -1:
		case 3:
			*ret0 = 0;
			*ret1 = 1;
			break;
			//case 3:
		case -1:
			*ret0 = 1;
			*ret1 = 0;
			break;
	}
}

void show_help(char *prog)
{
	fprintf(stderr, "Usage: %s <-d> <-k> <-i> <-h> <-r> <-s> <-e> <-f filter_constant> <-a> <file_with_1_byte_per_bit or file_with_floats>\n", prog);
	fprintf(stderr, "-h - show help\n-i accept float values (internal float_to_bits)\n\n-a turn on pseudo-afc (works only with -i)\n-f pseudo-afc averaging filter constant (default 0.0001)\n");
	fprintf(stderr, "-s try to display unknown SDS types as text\n-r try to reassemble fragmented PDUs\n");
	fprintf(stderr, "-e allow parsing of encrypted packets (note: this will return gibberish, because they are ENCRYPTED, it won't break any encryption etc)\n");
	fprintf(stderr, "-d dumpdir\n-k keystore\n");

}



static char *g_keystore_path = NULL;
static volatile int g_reload_keys = 0;
static void sighup_handler(int sig) { g_reload_keys = 1; }

int main(int argc, char **argv)
{
	int fd;
	int opt;
	struct tetra_rx_state *trs;
	struct tetra_mac_state *tms;

	char *tmphost;
	int accept_float=0;
	int do_afc=0;
	float filter=0;
	float filter_val=0.0001;
	float filter_goal=0;
	int ccounter=0;
	char tmpstr2[64];

	char *tetra_hack_record_file=NULL;
	int tetra_hack_recordfd=0;
	struct stat record_statbuf;

	//tetra_hack_reassemble_fragments=0;
	tetra_hack_all_sds_as_text=0;
	tetra_hack_allow_encrypted=0;


	/* Initialize tetra mac state and crypto state */
	tms = talloc_zero(tetra_tall_ctx, struct tetra_mac_state);
	tetra_mac_state_init(tms);
	tms->tcs = talloc_zero(NULL, struct tetra_crypto_state);
	tetra_crypto_state_init(tms->tcs);

	trs = talloc_zero(tetra_tall_ctx, struct tetra_rx_state);
	trs->burst_cb_priv = tms;

	while ((opt = getopt(argc, argv, "d:k:ihf:R:F:arse")) != -1) {
		switch (opt) {
			case 'd':
				tms->dumpdir = strdup(optarg);
				break;
			case 'k':
				g_keystore_path = optarg;
			load_keystore(optarg);
				break;
			case 'i':
				accept_float = 1;
				break;
			case 'a':
				do_afc=1;
				break;
			case 'f':
				filter_val=atof(optarg);
				break;
			case 'F':
				filter_goal=atof(optarg);
				break;
			case 'R':
				tetra_hack_record_file=optarg;
				break;
			case 'r':
				//tetra_hack_reassemble_fragments=1;
				break;
			case 's':
				tetra_hack_all_sds_as_text=1;
				break;
			case 'e':
				tetra_hack_allow_encrypted=1;
				break;
			case 'h':
				show_help(argv[0]);
				exit(0);

			default:
				fprintf(stderr, "Unknown option %c\n", opt);
		}
	}

	if (argc <= optind) {
		show_help(argv[0]);
		exit(2);
	}


	fd = open(argv[optind], O_RDONLY);
	if (fd < 0) {
		perror("open");
		exit(2);
	}

        /* sq5bpf */
        memset((void *)&tetra_hack_db,0,sizeof(tetra_hack_db));
        tetra_hack_live_idx=0;
        tetra_hack_live_lastseen=0;
        tetra_hack_live_socket=0;
        tetra_hack_packet_counter=0;

        /* IPC: key injection receiver socket */
        int tetra_key_rx_socket = 0;

        if (getenv("TETRA_HACK_PORT")) {
                tetra_hack_rxid=atoi(getenv("TETRA_HACK_RXID"));
        } else
        {
                tetra_hack_rxid=0;
        }
        if (getenv("TETRA_HACK_PORT")) {
                tetra_hack_live_socket=socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                tetra_hack_socklen=sizeof(struct sockaddr_in);
                tetra_hack_live_sockaddr.sin_family = AF_INET;
                tetra_hack_live_sockaddr.sin_port = htons(atoi(getenv("TETRA_HACK_PORT")));
                /* Second telive on port+1 for unencrypted monitor */
                tetra_hack_live_socket2=socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                tetra_hack_live_sockaddr2.sin_family = AF_INET;
                tetra_hack_live_sockaddr2.sin_port = htons(atoi(getenv("TETRA_HACK_PORT"))+1);
                tetra_hack_live_sockaddr2.sin_addr.s_addr = inet_addr(getenv("TETRA_HACK_IP") ? getenv("TETRA_HACK_IP") : "127.0.0.1");
                tmphost=getenv("TETRA_HACK_IP");
                if (!tmphost) {
                        tmphost="127.0.0.1";
                }
                //inet_aton("127.0.0.1", & tetra_hack_live_sockaddr.sin_addr);
                inet_aton(tmphost, & tetra_hack_live_sockaddr.sin_addr);
                if (tetra_hack_live_socket<1) tetra_hack_live_socket=0;
        }

        /* IPC: bind key injection listener if TETRA_KEY_PORT is set */
        if (getenv("TETRA_KEY_PORT")) {
                tetra_key_rx_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                if (tetra_key_rx_socket > 0) {
                        struct sockaddr_in key_addr;
                        memset(&key_addr, 0, sizeof(key_addr));
                        key_addr.sin_family = AF_INET;
                        key_addr.sin_addr.s_addr = INADDR_ANY;
                        key_addr.sin_port = htons(atoi(getenv("TETRA_KEY_PORT")));
                        if (bind(tetra_key_rx_socket, (struct sockaddr*)&key_addr, sizeof(key_addr)) < 0) {
                                perror("IPC key_rx bind");
                                close(tetra_key_rx_socket);
                                tetra_key_rx_socket = 0;
                        } else {
                                int flags = fcntl(tetra_key_rx_socket, F_GETFL, 0);
                                fcntl(tetra_key_rx_socket, F_SETFL, flags | O_NONBLOCK);
                                fprintf(stderr, "IPC: key receiver bound on port %s\n", getenv("TETRA_KEY_PORT"));
                        }
                }
        }

        tetra_hack_encoption=ENCOPTION_UNKNOWN;
        tetra_hack_seen_encryptions=0;



	tetra_gsmtap_init("localhost", 0);
#define BUFLEN 64
#define MAXVAL 5.0


	signal(SIGHUP, sighup_handler);
	while (1) {
		if (g_reload_keys && g_keystore_path) {
			g_reload_keys = 0;
			load_keystore(g_keystore_path);
			update_current_cck(tms->tcs);
			puts("tetra_crypto: keystore reloaded and CCK updated");
		}
		/* IPC: non-blocking check for inbound key packets */
		if (tetra_key_rx_socket) {
			char keybuf[512];
			ssize_t klen = recv(tetra_key_rx_socket, keybuf, sizeof(keybuf)-1, 0);
			if (klen > 0) {
				keybuf[klen] = '\0';
				if (strncmp(keybuf, "key ", 4) == 0) {
					int _mcc, _mnc, _addr, _ktype, _knum;
					uint32_t _kb[10];
					int _c = sscanf(keybuf,
						"key mcc %d mnc %d addr %d key_type %d key_num %d key %02X%02X%02X%02X%02X%02X%02X%02X%02X%02X",
						&_mcc, &_mnc, &_addr, &_ktype, &_knum,
						&_kb[0], &_kb[1], &_kb[2], &_kb[3], &_kb[4],
						&_kb[5], &_kb[6], &_kb[7], &_kb[8], &_kb[9]);
					if (_c == 15) {
						struct tetra_netinfo *_ni = get_network_info(_mcc, _mnc);
						if (_ni) {
							int _i = tcdb->num_keys;
							if (_i > 0 && (_i % TCDB_ALLOC_BLOCK_SIZE == 0))
								tcdb->keys = talloc_realloc(NULL, tcdb->keys, struct tetra_key, _i + TCDB_ALLOC_BLOCK_SIZE);
							tcdb->keys[_i].mcc = _mcc;
							tcdb->keys[_i].mnc = _mnc;
							tcdb->keys[_i].addr = _addr;
							tcdb->keys[_i].key_type = _ktype;
							tcdb->keys[_i].key_num = _knum;
							tcdb->keys[_i].index = _i;
							tcdb->keys[_i].network_info = _ni;
							for (int _j = 0; _j < 10; _j++) tcdb->keys[_i].key[_j] = (uint8_t)_kb[_j];
							tcdb->num_keys++;
							if (g_keystore_path) {
								FILE *_kf = fopen(g_keystore_path, "a");
								if (_kf) { fprintf(_kf, "%s\n", keybuf); fclose(_kf); }
							}
							update_current_cck(tms->tcs);
							fprintf(stderr, "IPC: key added addr=%d key_num=%d\n", _addr, _knum);
						} else {
							fprintf(stderr, "IPC: key rejected — no network info for mcc=%d mnc=%d\n", _mcc, _mnc);
						}
					} else {
						fprintf(stderr, "IPC: key parse failed (%d/15 fields)\n", _c);
					}
				}
			}
		}

		uint8_t buf[BUFLEN];
		int len;


		int i;
		if (accept_float) {
			int rc;
			int rc2;
			float fl[BUFLEN];
			rc = read(fd, &fl, sizeof(fl));
			if (rc < 0) {
				perror("read");
				exit(1);
			} else if (rc == 0)
				break;
			rc2=rc/sizeof(float);
			for(i=0;i<rc2;i++) {

				if ((fl[i]>-MAXVAL)&&(fl[i]<MAXVAL))
					filter=filter*(1.0-filter_val)+(fl[i]-filter_goal)*filter_val;
				if (do_afc) {
					rc = process_sym_fl(fl[i]-filter);
				} else {
					rc = process_sym_fl(fl[i]);
				}
				sym_int2bits(rc, &buf[2*i],&buf[2*i+1]);

			}
			len=rc2*2;

		}
		else
		{

			len = read(fd, buf, sizeof(buf));
			if (len < 0) {
				perror("read");
				exit(1);
			} else if (len == 0) {
				printf("EOF");
				break;
			}
		}


		if (tetra_hack_record_file)
		{
			if (lstat(tetra_hack_record_file,&record_statbuf)==0) {
				if (tetra_hack_recordfd<1) { tetra_hack_recordfd=open(tetra_hack_record_file,O_WRONLY|O_APPEND); }
			} else {
				/* record file disappeared */
				if (tetra_hack_recordfd) { close(tetra_hack_recordfd); tetra_hack_recordfd=0; }
			}
			if (tetra_hack_recordfd) { write(tetra_hack_recordfd,buf, len); }
		}

		tetra_burst_sync_in(trs, buf, len);
		           if (accept_float) {
                        ccounter++;
                        if (ccounter>50)
                        {
                                fprintf(stderr,"\n### AFC: %f\n",filter);

                                sprintf(tmpstr2,"TETMON_begin FUNC:AFCVAL AFC:%i RX:%i TETMON_end",(int) (filter*100.0),tetra_hack_rxid);
                                sendto(tetra_hack_live_socket, (char *)&tmpstr2, strlen((char *)&tmpstr2)+1, 0, (struct sockaddr *)&tetra_hack_live_sockaddr, tetra_hack_socklen);

                                ccounter=0;
                        }
                }

	}

	free(tms->dumpdir);
	talloc_free(trs);
	talloc_free(tms->tcs);
	talloc_free(tms);

	exit(0);
}

/*
 * OpenMODBUS/TCP to RS-232/485 MODBUS RTU gateway
 *
 * conn.c - connections management procedures
 *
 * Copyright (c) 2002-2003, 2013, 2015 Victor Antonovich (v.antonovich@gmail.com)
 * Copyright (c) 2011 Andrew Denysenko <nitr0@seti.kr.ua>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * - Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 *
 * - Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * $Id: conn.c,v 1.3 2015/02/25 10:33:57 kapyar Exp $
 */

#include "conn.h"
#include "queue.h"
#include "state.h"
#include <sys/stat.h>

/* global variables */
extern int server_sd;
extern queue_t queue;
extern ttydata_t tty;
extern cfg_t cfg;

conn_t *actconn; /* last active connection */
int max_sd; /* major descriptor in the select() sets */

void conn_tty_start(ttydata_t *tty, conn_t *conn);
ssize_t conn_read(int d, void *buf, size_t nbytes);
ssize_t conn_write(int d, void *buf, size_t nbytes, int istty);
void conn_fix_request_header_len(conn_t *conn, unsigned char len);

#define FD_MSET(d, s) do { FD_SET(d, s); max_sd = MAX(d, max_sd); } while (0);

static unsigned short upstream_tid_counter = 1;
static unsigned char saved_client_tid_h = 0;
static unsigned char saved_client_tid_l = 0;
static unsigned char saved_req_fc = 0;
static unsigned char saved_req_b2 = 0;
static unsigned char saved_req_b3 = 0;
static unsigned char saved_req_b4 = 0;
static unsigned char saved_req_b5 = 0;
static int actconn_aborted = 0;

/* Static + live register logging filter state */
static int cur_req_matched = 0;
static unsigned char cur_req_fc = 0;
static unsigned short cur_req_start = 0;
static unsigned short cur_req_count = 0;
static char cached_filter_str[INTBUFSIZE + 1] = "";
static time_t cached_filter_mtime = 0;

static void
reg_filter_reload(void)
{
  struct stat st;
  FILE *fp;
  size_t n;

  if (*cfg.reg_filter_file == '\0') return;

  if (stat(cfg.reg_filter_file, &st) != 0)
  {
    if (*cached_filter_str != '\0')
    {
      *cached_filter_str = '\0';
      cached_filter_mtime = 0;
      logw(2, "[FILTER] live file removed");
    }
    return;
  }

  if (st.st_mtime == cached_filter_mtime && cached_filter_mtime != 0)
    return;

  cached_filter_mtime = st.st_mtime;
  fp = fopen(cfg.reg_filter_file, "r");
  if (!fp) return;

  n = fread(cached_filter_str, 1, INTBUFSIZE, fp);
  fclose(fp);
  cached_filter_str[n] = '\0';
  while (n > 0 && (cached_filter_str[n - 1] == '\n' || cached_filter_str[n - 1] == '\r' || cached_filter_str[n - 1] == ' '))
    cached_filter_str[--n] = '\0';

  if (*cached_filter_str != '\0')
    logw(2, "[FILTER] active: %s", cached_filter_str);
  else
    logw(2, "[FILTER] cleared");
}

static int
reg_filter_match_spec(const char *spec, unsigned int req_start, unsigned int req_end)
{
  char buf[INTBUFSIZE + 1];
  char *tok, *saveptr = NULL;

  if (!spec || *spec == '\0') return 0;
  strncpy(buf, spec, INTBUFSIZE);
  buf[INTBUFSIZE] = '\0';

  for (tok = strtok_r(buf, ",", &saveptr); tok != NULL; tok = strtok_r(NULL, ",", &saveptr))
  {
    char *dash = strchr(tok, '-');
    char *endp = NULL;
    unsigned long f_start = strtoul(tok, &endp, 0);
    unsigned long f_end = f_start;
    if (dash)
      f_end = strtoul(dash + 1, &endp, 0);
    if (req_end >= f_start && req_start <= f_end)
      return 1;
  }
  return 0;
}

static int
reg_filter_check(const unsigned char *pdu, unsigned int pdu_len)
{
  unsigned int req_start, req_end;

  cur_req_matched = 0;
  if ((*cfg.reg_filter == '\0' && *cfg.reg_filter_file == '\0') || pdu_len < 6)
    return 0;

  reg_filter_reload();
  if (*cfg.reg_filter == '\0' && *cached_filter_str == '\0')
    return 0;

  cur_req_fc = pdu[1];
  cur_req_start = ((unsigned short)pdu[2] << 8) | pdu[3];
  cur_req_count = (cur_req_fc == 5 || cur_req_fc == 6)
                    ? 1
                    : (((unsigned short)pdu[4] << 8) | pdu[5]);
  if (cur_req_count == 0) cur_req_count = 1;

  req_start = cur_req_start;
  req_end = req_start + cur_req_count - 1;

  if (reg_filter_match_spec(cfg.reg_filter, req_start, req_end) ||
      reg_filter_match_spec(cached_filter_str, req_start, req_end))
  {
    cur_req_matched = 1;
    return 1;
  }
  return 0;
}

static void
reg_filter_log_frame(const char *dir, const unsigned char *frame, unsigned int len)
{
  char hex[780];
  unsigned int i, pos = 0;
  if (!cur_req_matched) return;
  for (i = 0; i < len && pos + 4 < sizeof(hex); i++)
    pos += snprintf(hex + pos, sizeof(hex) - pos, "%02X ", frame[i]);
  if (pos > 0) hex[pos - 1] = '\0';
  else hex[0] = '\0';
  logw(2, "[FILTER 0x%04X..0x%04X FC=0x%02X] %s (%uB): %s",
       cur_req_start, (unsigned short)(cur_req_start + cur_req_count - 1),
       cur_req_fc, dir, len, hex);
}

/* TCP upstream reconnect handling */
#define UPSTREAM_CONNECT_TIMEOUT_MS  2000   /* max. duration of one connect() attempt */
#define UPSTREAM_BACKOFF_MIN_MS       500
#define UPSTREAM_BACKOFF_MAX_MS     30000
static long upstream_backoff_ms = 0;
static struct timeval upstream_retry_at = { 0, 0 };

/* the active connection was closed by the client while its request is in flight */
#define ACTCONN_GONE() (actconn == NULL || actconn_aborted)

/*
 * Validate a frame received from the TCP upstream
 * Return:  1 - frame is the reply to the active request (client TID restored)
 *          0 - frame is incomplete or damaged
 *         -1 - complete, well-formed frame of ANOTHER transaction (e.g. a late
 *              reply to an earlier request that already timed out): the caller
 *              must drop it and keep waiting for the real reply
 */
static int tcp_upstream_validate_and_fix(ttydata_t *t, conn_t *ac)
{
  unsigned int mbap_len;
  unsigned short rx_tid;
  unsigned char rx_fc;

  if (ac == NULL || actconn_aborted) return 0;
  if (t->ptrbuf < HDRSIZE + 2 || (size_t)t->ptrbuf > sizeof(ac->buf)) return 0;

  /* Protocol ID must be 0x0000 */
  if (t->rxbuf[2] != 0 || t->rxbuf[3] != 0) return 0;

  rx_tid = WORD_RD_BE(t->rxbuf + MB_TRANS_ID_H);
  mbap_len = WORD_RD_BE(t->rxbuf + MB_LENGTH_H);
  rx_fc = t->rxbuf[HDRSIZE + 1];

  /* Transaction ID must match the active upstream request */
  if (rx_tid != upstream_tid_counter)
    return (mbap_len >= 2 && t->ptrbuf == HDRSIZE + mbap_len) ? -1 : 0;

  /* Vendor quirk fix: FC 0x06 & FC 0x10 often return truncated 8..11 byte replies instead of 12 bytes */
  if (cfg.tcp_short_write &&
      (saved_req_fc == 0x10 || saved_req_fc == 0x06) &&
      rx_fc == saved_req_fc && mbap_len == 6 &&
      t->ptrbuf >= HDRSIZE + 2 && t->ptrbuf < HDRSIZE + 6) {
    t->rxbuf[HDRSIZE + 2] = saved_req_b2;
    t->rxbuf[HDRSIZE + 3] = saved_req_b3;
    t->rxbuf[HDRSIZE + 4] = saved_req_b4;
    t->rxbuf[HDRSIZE + 5] = saved_req_b5;
    t->ptrbuf = HDRSIZE + 6;
  }

  if (t->ptrbuf != HDRSIZE + mbap_len) return 0;

  /* Restore original client Transaction ID */
  t->rxbuf[MB_TRANS_ID_H] = saved_client_tid_h;
  t->rxbuf[MB_TRANS_ID_L] = saved_client_tid_l;
  return 1;
}

/*
 * TCP upstream: drop the connection. Never blocks; the connection is
 * re-established on demand by upstream_ensure() when the next request starts.
 */
static void
upstream_drop(void)
{
  if (tty.fd >= 0) close(tty.fd);
  tty.fd = -1;
  state_tty_set(&tty, TTY_PAUSE);
}

/*
 * TCP upstream: make sure the connection is up. A failed attempt is bounded
 * by UPSTREAM_CONNECT_TIMEOUT_MS and followed by an exponential backoff
 * (500 ms ... 30 s) during which no further attempt is made.
 * Return: RC_OK if connected, RC_ERR otherwise
 */
static int
upstream_ensure(void)
{
  struct timeval now;

  if (tty.fd >= 0) return RC_OK;

  (void)gettimeofday(&now, NULL);
  if (now.tv_sec < upstream_retry_at.tv_sec ||
      (now.tv_sec == upstream_retry_at.tv_sec &&
       now.tv_usec < upstream_retry_at.tv_usec))
    return RC_ERR; /* still backing off */

  tty.fd = sock_connect_upstream(cfg.upstream_host, cfg.upstream_port, TRUE,
                                 UPSTREAM_CONNECT_TIMEOUT_MS);
  if (tty.fd < 0)
  {
    tty.fd = -1;
    upstream_backoff_ms = upstream_backoff_ms
      ? MIN(upstream_backoff_ms * 2, UPSTREAM_BACKOFF_MAX_MS)
      : UPSTREAM_BACKOFF_MIN_MS;
    (void)gettimeofday(&now, NULL);
    upstream_retry_at.tv_sec  = now.tv_sec + upstream_backoff_ms / 1000;
    upstream_retry_at.tv_usec = now.tv_usec + (upstream_backoff_ms % 1000) * 1000;
    if (upstream_retry_at.tv_usec >= 1000000)
    {
      upstream_retry_at.tv_sec++;
      upstream_retry_at.tv_usec -= 1000000;
    }
    if (strchr(cfg.upstream_host, ':'))
      logw(1, "upstream tcp://[%s]:%u not reachable, next attempt in %ld ms",
           cfg.upstream_host, (unsigned)cfg.upstream_port, upstream_backoff_ms);
    else
      logw(1, "upstream tcp://%s:%u not reachable, next attempt in %ld ms",
           cfg.upstream_host, (unsigned)cfg.upstream_port, upstream_backoff_ms);
    return RC_ERR;
  }
  upstream_backoff_ms = 0;
  if (strchr(cfg.upstream_host, ':'))
    logw(2, "connected to upstream tcp://[%s]:%u",
         cfg.upstream_host, (unsigned)cfg.upstream_port);
  else
    logw(2, "connected to upstream tcp://%s:%u",
         cfg.upstream_host, (unsigned)cfg.upstream_port);
  return RC_OK;
}

int tty_reopen()
{
  logw(3, "tty re-opening...");
  tty_close(&tty);
  tty_init(&tty);
  if (tty_open(&tty) != RC_OK)
  {
#ifdef LOG
    logw(0, "tty_reopen():"
           " can't open tty device %s (%s)",
           cfg.ttyport, strerror(errno));
#endif
    return RC_ERR;
  }
  state_tty_set(&tty, TTY_PAUSE);
  logw(3, "tty re-opened.");
  return RC_OK;
}

void tty_reinit()
{
  if (cfg.is_tcp_upstream)
  { /* don't block the whole gateway while the upstream is down:
       drop the connection, it is re-established on the next request */
    logw(3, "upstream connection dropped, will reconnect on demand");
    upstream_drop();
    return;
  }
  logw(3, "trying to re-open tty...");
  long delay = 100000l; /* initial open retry delay, 100 msecs */
  while (tty_reopen())
  {
    usleep(delay);
    if (sig_flag) sig_exec(); /* check for signals */
    delay = MIN(delay*2, 3000000l); /* retry delay exponential backoff, up to 3 secs */
  }
}

/*
 * Connections startup initialization
 * Parameters: none
 * Return: RC_OK in case of success, RC_ERR otherwise
 */
int
conn_init(void)
{
  /* tty or upstream tcp initialization */
  if (cfg.is_tcp_upstream)
  {
    memset(&tty, 0, sizeof(tty));
    tty.fd = -1;
    /* the upstream may be down at startup: keep running, reconnect on demand */
    (void)upstream_ensure();
  }
  else
  {
    tty_init(&tty);
    if (tty_open(&tty) != RC_OK)
    {
#ifdef LOG
      logw(0, "conn_init():"
             " can't open tty device %s (%s)",
             cfg.ttyport, strerror(errno));
#endif
      return RC_ERR;
    }
  }
  state_tty_set(&tty, TTY_PAUSE);

  /* create server socket */
  if ((server_sd = sock_create_server(cfg.serveraddr, cfg.serverport, TRUE)) < 0)
  {
#ifdef LOG
    logw(0, "conn_init():"
           " can't create listen socket (%s)",
           (errno != 0) ? strerror(errno) : "failed");
#endif
    return RC_ERR;
  }

  /* connections queue initialization */
  queue_init(&queue);

  return RC_OK;
}

/*
 * Open new client connection
 * Parameters: none
 * Return: none
 */
void
conn_open(void)
{
  int sd;
  conn_t *newconn;
  struct sockaddr_storage rmt_addr;
  char ipstr[INET6_ADDRSTRLEN];

  if ((sd = sock_accept(server_sd, (struct sockaddr *)&rmt_addr,
                        sizeof(rmt_addr), TRUE)) == RC_ERR)
  { /* error in conn_accept() */
#ifdef LOG
    logw(0, "conn_open(): error in accept() (%s)", strerror(errno));
#endif
    return;
  }
 inet_ntop(rmt_addr.ss_family, sock_addr((struct sockaddr *)&rmt_addr),
           ipstr, sizeof(ipstr));
#ifdef LOG
  logw(2, "conn_open(): accepting connection from %s", ipstr);
#endif
  /* compare descriptor of connection with FD_SETSIZE */
  if (sd >= FD_SETSIZE)
  {
#ifdef LOG
    logw(1, "conn_open(): FD_SETSIZE limit reached,"
           " connection from %s will be dropped", ipstr);
#endif
    close(sd);
    return;
  }
  /* check current number of connections */
  if (queue.len == cfg.maxconn)
  {
#ifdef LOG
    logw(1, "conn_open(): number of connections limit reached,"
           " connection from %s will be dropped", ipstr);
#endif
    close(sd);
    return;
  }
  /* enqueue connection */
  newconn = queue_new_elem(&queue);
  newconn->sd = sd;
  memcpy((void *) &newconn->remote_addr, &ipstr, sizeof(ipstr));
  state_conn_set(newconn, CONN_HEADER);
}

/*
 * Close client connection
 * Parameters: CONN - ptr to connection to close
 * Return: pointer to next queue element
 */
conn_t *
conn_close(conn_t *conn)
{
  conn_t *nextconn;
#ifdef LOG
  logw(2, "conn_close(): closing connection from %s", conn->remote_addr);
#endif
  /* close socket */
  close(conn->sd);
  /* get pointer to next element */
  nextconn = queue_next_elem(&queue, conn);
  /* dequeue connection */
  queue_delete_elem(&queue, conn);
  if (nextconn == conn) nextconn = NULL;
  if (actconn == conn) {
    actconn = NULL;
    actconn_aborted = 1;
  }
  return nextconn;
}

/*
 * Start tty transaction
 * Parameters: TTY - ptr to tty structure,
 *             CONN - ptr to active connection
 * Return: none
 */
void
conn_tty_start(ttydata_t *tty, conn_t *conn)
{
  if (cfg.is_tcp_upstream)
  {
    unsigned int total_len;

    if (upstream_ensure() != RC_OK)
    { /* upstream is down: answer with "Gateway Target Device Failed to
         Respond", the next request tries to reconnect again */
      modbus_ex_write(conn->buf, MB_EX_TIMEOUT);
      state_conn_set(conn, CONN_RESP);
      state_tty_set(tty, TTY_PAUSE);
      actconn = conn;
      actconn_aborted = 0;
      return;
    }
    /* same framing as the request reader (length low byte); never read
       past conn->buf and never write past tty->txbuf */
    total_len = HDRSIZE + MB_FRAME(conn->buf, MB_LENGTH_L);
    if (total_len > sizeof(conn->buf)) total_len = sizeof(conn->buf);
    if (total_len > TTY_BUFSIZE) total_len = TTY_BUFSIZE;
    (void)memcpy((void *)tty->txbuf, (void *)conn->buf, total_len);
    tty->txlen = total_len;
    /* keep the forwarded MBAP length consistent with what is actually sent */
    WORD_WR_BE(tty->txbuf + MB_LENGTH_H, total_len - HDRSIZE);

    saved_client_tid_h = conn->buf[MB_TRANS_ID_H];
    saved_client_tid_l = conn->buf[MB_TRANS_ID_L];
    saved_req_fc       = (total_len > HDRSIZE + 1) ? conn->buf[HDRSIZE + 1] : 0;
    saved_req_b2       = (total_len > HDRSIZE + 2) ? conn->buf[HDRSIZE + 2] : 0;
    saved_req_b3       = (total_len > HDRSIZE + 3) ? conn->buf[HDRSIZE + 3] : 0;
    saved_req_b4       = (total_len > HDRSIZE + 4) ? conn->buf[HDRSIZE + 4] : 0;
    saved_req_b5       = (total_len > HDRSIZE + 5) ? conn->buf[HDRSIZE + 5] : 0;

    upstream_tid_counter++;
    if (upstream_tid_counter == 0) upstream_tid_counter = 1;
    WORD_WR_BE(tty->txbuf + MB_TRANS_ID_H, upstream_tid_counter);
    if (total_len > HDRSIZE && reg_filter_check(tty->txbuf + HDRSIZE, total_len - HDRSIZE))
      reg_filter_log_frame("REQ", tty->txbuf, total_len);
  }
  else
  {
    (void)memcpy((void *)tty->txbuf,
                 (void *)(conn->buf + HDRSIZE),
                 MB_FRAME(conn->buf, MB_LENGTH_L));
    modbus_crc_write(tty->txbuf, MB_FRAME(conn->buf, MB_LENGTH_L));
    tty->txlen = MB_FRAME(conn->buf, MB_LENGTH_L) + CRCSIZE;
    if (reg_filter_check(tty->txbuf, MB_FRAME(conn->buf, MB_LENGTH_L)))
      reg_filter_log_frame("REQ", tty->txbuf, tty->txlen);
  }
  state_tty_set(tty, TTY_RQST);
  actconn = conn;
  actconn_aborted = 0;
}

/*
 * Read() wrapper. Read nomore BYTES from descriptor D in buffer BUF
 * Return: number of successfully read bytes,
 *         RC_ERR in case of error.
 */
ssize_t
conn_read(int d, void *buf, size_t nbytes)
{
  int rc;
  do
  { /* trying read from descriptor while breaked by signals */
    rc = read(d, buf, nbytes);
  } while (rc == -1 && errno == EINTR);
  return (rc < 0) ? (errno == EAGAIN ? RC_EAGAIN : RC_ERR) : rc;
}

#include <stdio.h>
#include <stdlib.h>


/*
 * Write() wrapper. Write no more than BYTES to descriptor D from buffer BUF
 * Return: number of successfully written bytes,
 *         RC_ERR in case of error.
 */
ssize_t
conn_write(int d, void *buf, size_t nbytes, int istty)
{
  int rc;
  fd_set fs;

#ifdef TRXCTL
  if (istty && cfg.trxcntl != TRX_ADDC)
  {
    tty_set_tx(d);
    tty_delay(35000000l/cfg.ttyspeed);
  }
#endif

  FD_ZERO(&fs);
  FD_SET(d, &fs);
  do
  {
    rc = write(d, buf, nbytes);
  } while (rc == -1 && errno == EINTR);

#ifdef TRXCTL
  if (istty && cfg.trxcntl != TRX_ADDC )
  {
    // one char more delay to prevent too early GPIO switch on some HW
    tty_delay(DV((nbytes + 1), tty.bpc, cfg.ttyspeed));
    tty_set_rx(d);
  }
#endif

  return (rc < 0) ? RC_ERR : rc;
}

#if 0
/*
 * Select() wrapper with signal checking.
 * Return: number number of ready descriptors,
 *         RC_ERR in case of error.
 */
int
conn_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
            struct timeval *timeout)
{
  int rc;
  do
  { /* trying to select() while breaked by signals */
    rc = select(nfds, readfds, writefds, exceptfds, timeout);
  } while (rc == -1 && errno == EINTR);
  return (rc < 0) ? RC_ERR : rc;
}
#endif

/*
 * Validate received RTU response bounds and CRC
 * Parameters: MOD - ptr to tty structure
 * Return: non-zero if response is valid, 0 otherwise
 */
static int
conn_tty_resp_valid(ttydata_t *mod)
{
  if (mod->ptrbuf > TTY_BUFSIZE || mod->rxoffset > mod->ptrbuf)
    return 0;
  /* Check if there is enough data for an error response
     and if the error flag is set in the function code */
  if ((mod->ptrbuf - mod->rxoffset >= MB_ERR_LEN) &&
      !(mod->txbuf[TTY_FCODE_IDX] & TTY_ERR_MASK) &&
      (mod->rxbuf[mod->rxoffset + TTY_FCODE_IDX] & TTY_ERR_MASK))
  {
    /* This is an error response, set the length to
       5 (1 + 1 + 1 + 2) = Slave Address + Function Code + Error Code + CRC */
    mod->ptrbuf = mod->rxoffset + MB_ERR_LEN;
  }
  return (mod->ptrbuf - mod->rxoffset >= MB_MIN_LEN &&
          modbus_crc_correct(mod->rxbuf + mod->rxoffset,
                             mod->ptrbuf - mod->rxoffset));
}

/*
 * Connections serving loop
 * Parameters: none
 * Return: none
 */
void
conn_loop(void)
{
  int rc, max_sd, len, min_timeout;
  unsigned int i;
  fd_set sdsetrd, sdsetwr;
  struct timeval ts, tts, t_out;
  unsigned long tval, tout_sec, tout = 0ul;
  conn_t *curconn = NULL;
#ifdef DEBUG
  char t[1025], v[5];
#endif

  while (TRUE)
  {
    /* check for the signals */
    if (sig_flag) sig_exec();

    /* update FD_SETs */
    FD_ZERO(&sdsetrd);
    max_sd = server_sd;
    FD_MSET(server_sd, &sdsetrd);
    FD_ZERO(&sdsetwr);

    /* update FD_SETs by TCP connections */
    len = queue.len;
    curconn = queue.beg;
    min_timeout = cfg.conntimeout;
    while (len--)
    {
      switch (curconn->state)
      {
        case CONN_HEADER:
        case CONN_RQST_FUNC:
        case CONN_RQST_NVAL:
        case CONN_RQST_TAIL:
          FD_MSET(curconn->sd, &sdsetrd);
          break;
        case CONN_RESP:
          FD_MSET(curconn->sd, &sdsetwr);
          break;
      }
      min_timeout = MIN(min_timeout, curconn->timeout);
      curconn = queue_next_elem(&queue, curconn);
    }

    /* update FD_SETs by tty connection */
    if (tty.fd >= 0)
    {
      FD_MSET(tty.fd, &sdsetrd);
      if (tty.state == TTY_RQST) FD_MSET(tty.fd, &sdsetwr);
    }

    if (tty.timer)
    { /* tty.timer is non-zero in TTY_PAUSE, TTY_RESP states */
      t_out.tv_sec = tty.timer / 1000000ul;
      t_out.tv_usec = tty.timer % 1000000ul;
    }
    else
    {
      t_out.tv_usec = 0ul;
      if (cfg.conntimeout)
        t_out.tv_sec = min_timeout; /* minor timeout value */
      else
        t_out.tv_sec = 10ul; /* XXX default timeout value */
    }

    (void)gettimeofday(&ts, NULL); /* make timestamp */

#ifdef DEBUG
    logw(7, "conn_loop(): select(): max_sd = %d, t_out = %06lu:%06lu ",
           max_sd, t_out.tv_sec, t_out.tv_usec);
#endif
    rc = select(max_sd + 1, &sdsetrd, &sdsetwr, NULL, &t_out);
#ifdef DEBUG
    logw(7, "conn_loop(): select() returns %d ", rc);
#endif
    if (rc < 0)
    { /* some error caused while select() */
      if (errno == EINTR) continue; /* process signals */
      /* unrecoverable error in select(), exiting */
#ifdef LOG
      logw(0, "conn_loop(): error in select() (%s)", strerror(errno));
#endif
/*      break; */
    }

    /* calculating elapsed time */
    (void)gettimeofday(&tts, NULL);
    tval = 1000000ul * (tts.tv_sec - ts.tv_sec) +
                       (tts.tv_usec - ts.tv_usec);

    /* modify tty timer */
    if (tty.timer)
    { /* tty timer is active */
      if (tty.timer <= tval)
        switch (tty.state)
        { /* timer expired */
          case TTY_PAUSE:
            /* inter-request pause elapsed */
            /* looking for connections in CONN_TTY state */
            curconn = state_conn_search(&queue, actconn, CONN_TTY);
            if (curconn != NULL)
              conn_tty_start(&tty, curconn);
            else
              state_tty_set(&tty, TTY_READY);
            break;
          case TTY_RESP:
          case TTY_PROC:
            /* checking for received data */
            if (tty.fd >= 0 && FD_ISSET(tty.fd, &sdsetrd)) break;
            if (ACTCONN_GONE())
            { /* client closed the connection, nobody waits for the response */
              state_tty_set(&tty, TTY_PAUSE);
              break;
            }
            /* response timeout handling */
            if (!tty.ptrbuf)
            {/* there no bytes received */
#ifdef DEBUG
              logw(5, "tty: response timeout", tty.ptrbuf);
#endif
              if (!tty.trynum) {
                if (actconn != NULL && !actconn_aborted)
                  modbus_ex_write(actconn->buf, MB_EX_TIMEOUT);
              }
              else
              { /* retry request */
#ifdef DEBUG
                logw(5, "tty: attempt to retry request (%u of %u)",
                       cfg.maxtry - tty.trynum + 1, cfg.maxtry);
#endif
                state_tty_set(&tty, TTY_RQST);
                FD_SET(tty.fd, &sdsetwr);
                break;
              }
            }
            else
            { /* some data received */
#ifdef DEBUG
              logw(5, "tty: response read (total %d bytes, offset %d bytes)", tty.ptrbuf, tty.rxoffset);
#endif
              int ok_t = (cfg.is_tcp_upstream
                ? tcp_upstream_validate_and_fix(&tty, actconn)
                : conn_tty_resp_valid(&tty)) > 0;
              if (ok_t)
              { /* received response is correct, make OpenMODBUS response */
#ifdef DEBUG
                logw(5, "tty: response is correct");
                t[0] = '\0';
                for (i = 0; i < tty.ptrbuf; i++) {
                  sprintf(v, "[%2.2x]", tty.rxbuf[i]);
                  strncat(t, v, 1024-strlen(t));
                }
                logw(9, "tty: response: %s", t);
#endif
                if (cfg.is_tcp_upstream) {
                  (void)memcpy((void *)actconn->buf, (void *)tty.rxbuf, tty.ptrbuf);
                  reg_filter_log_frame("RSP", tty.rxbuf, tty.ptrbuf);
                } else {
                  (void)memcpy((void *)(actconn->buf + HDRSIZE),
                               (void *)(tty.rxbuf + tty.rxoffset), tty.ptrbuf - CRCSIZE - tty.rxoffset);
                  WORD_WR_BE(actconn->buf + MB_LENGTH_H, tty.ptrbuf - CRCSIZE - tty.rxoffset);
                  reg_filter_log_frame("RSP", tty.rxbuf + tty.rxoffset, tty.ptrbuf - tty.rxoffset);
                }
              }
              else
              {
                /* received response is incomplete or CRC failed */
#ifdef DEBUG
                t[0] = '\0';
                for (i = 0; i < tty.ptrbuf; i++) {
                  sprintf(v, "[%2.2x]", tty.rxbuf[i]);
                  strncat(t, v, 1024-strlen(t));
                }
                logw(5, "tty: response is incorrect: %s", t);
#endif
                if (!tty.trynum) {
                  if (cfg.is_tcp_upstream) upstream_drop();
                  if (actconn != NULL && !actconn_aborted)
                    modbus_ex_write(actconn->buf, MB_EX_CRC);
#ifdef DEBUG
                  logw(3, "tty: response is incorrect (%d of %d bytes, offset %d), return error", tty.ptrbuf,
                    tty.rxoffset + tty.rxlen, tty.rxoffset);
#endif
                } else
                { /* retry request */
#ifdef DEBUG
                  logw(5, "tty: attempt to retry request (%u of %u)",
                         cfg.maxtry - tty.trynum + 1, cfg.maxtry);
#endif
                  state_tty_set(&tty, TTY_RQST);
                  FD_SET(tty.fd, &sdsetwr);
                  break;
                }
              }
            }
            /* switch connection to response state */
            if (actconn != NULL && !actconn_aborted)
              state_conn_set(actconn, CONN_RESP);
            /* make inter-request pause */
            state_tty_set(&tty, TTY_PAUSE);
            break;
          case TTY_RQST:
#ifdef DEBUG
            logw(5, "tty: TTY_RQST timeout");
#endif
	    break;
        }
      else
        tty.timer -= tval;
    }

    if (cfg.conntimeout)
    { /* expire staled connections */
      tout += tval;
      tout_sec = tout / 1000000ul;
      if (tout_sec)
      { /* at least one second elapsed, check for staled connections */
        len = queue.len;
        curconn = queue.beg;
        while (len--)
        {
          curconn->timeout -= tout_sec;
          if (curconn->timeout <= 0)
          { /* timeout expired */
            if (curconn->state == CONN_TTY)
            { /* deadlock in CONN_TTY state, make attempt to reinitialize serial port */
#ifdef LOG
              logw(0, "conn[%s]: state CONN_TTY deadlock.", curconn->remote_addr);
#endif
              tty_reinit();
            }
            /* purge connection */
#ifdef LOG
            logw(2, "conn[%s]: timeout, closing connection", curconn->remote_addr);
#endif
            curconn = conn_close(curconn);
            continue;
          }
          curconn = queue_next_elem(&queue, curconn);
        }
        tout = tout % 1000000ul;
      }
    }

    /* checking for pending connections */
    if (FD_ISSET(server_sd, &sdsetrd)) conn_open();

    /* tty processing */
    if (tty.state == TTY_RQST && tty.fd >= 0)
      if (FD_ISSET(tty.fd, &sdsetwr))
      {
        if (!cfg.is_tcp_upstream) tcflush(tty.fd, TCIOFLUSH);
        rc = conn_write(tty.fd, tty.txbuf + tty.ptrbuf,
                        tty.txlen - tty.ptrbuf, cfg.is_tcp_upstream ? 0 : 1);
        if (rc <= 0)
        { /* error - make attempt to reinitialize serial port */
#ifdef LOG
          logw(0, "tty: error in write() (%s)", strerror(errno));
#endif
          tty_reinit();
          if (cfg.is_tcp_upstream) continue; /* connection dropped, request is restarted later */
        }
#ifdef DEBUG
        logw(7, "tty: written %d bytes", rc);
#endif
        tty.ptrbuf += rc;
        if (tty.ptrbuf == tty.txlen)
        { /* request transmitting completed, switch to TTY_RESP */
#ifdef DEBUG
          logw(7, "tty: request written (total %d bytes)", tty.txlen);
#endif
          /* Modbus/TCP: unit id 0 gets a normal reply from most devices,
             so only RTU requests to address 0 are real broadcasts */
          if (!cfg.is_tcp_upstream && !tty.txbuf[0])
          {
#ifdef DEBUG
            logw(5, "conn[%s]: broadcast request sent", curconn->remote_addr);
#endif
            /* broadcast request sent, no reply expected from TTY*/
            state_tty_set(&tty, TTY_PAUSE);
            if (actconn != NULL && !actconn_aborted)
            {
                if (cfg.replyonbroadcast)
                    state_conn_set(actconn, CONN_RESP);
                else
                    state_conn_set(actconn, CONN_HEADER);
            }

          }
          else if (cfg.is_tcp_upstream)
          {
            state_tty_set(&tty, TTY_RESP);
            tty.rxlen = HDRSIZE;
          }
          else
          {
            state_tty_set(&tty, TTY_RESP);
            switch (tty.txbuf[1]) {
              case 1:
              case 2:
                tty.rxlen = 5 + (tty.txbuf[4] * 256 + tty.txbuf[5] + 7)/8;
                break;
              case 3:
              case 4:
              case 23: /* Read/Write Multiple Registers (0x17): the read part of the
                          response has the same [addr][fc][byteCount][data][crc] layout
                          as FC3/4, with byteCount = readQty*2 and the readQty low byte
                          at txbuf[5]. Without this, FC23 fell through to `default`
                          (rxlen = TTY_BUFSIZE), so the response timer below was NOT
                          extended for the reply's transmit time and large replies were
                          truncated -> CRC error -> exception 4. */
                tty.rxlen = 5 + tty.txbuf[5] * 2;
                break;
              case 7:
                tty.rxlen = 5;
                break;
              case 11:
              case 15:
              case 16:
                tty.rxlen = 8;
                break;
              default:
                /* Unknown/vendor-specific FC: use full buffer and rely on
                   timeout + CRC to determine actual response length */
                tty.rxlen = TTY_BUFSIZE;
                break;
            }
            if (tty.rxlen > TTY_BUFSIZE)
              tty.rxlen = TTY_BUFSIZE;
            if (tty.rxlen < TTY_BUFSIZE)
              tty.timer += DV(tty.rxlen, tty.bpc, tty.speed);
#ifdef DEBUG
            logw(5, "tty: estimated %d bytes, waiting %lu usec", tty.rxlen, tty.timer);
#endif
          }
        }
      }

    if (tty.fd >= 0 && FD_ISSET(tty.fd, &sdsetrd))
    {
      if (tty.state == TTY_RESP)
      {
        unsigned int rxend = MIN(tty.rxlen + tty.rxoffset, TTY_BUFSIZE);
        /* A replayed echo candidate can exceed the expected response length.
           Check before subtracting, and never read beyond the actual buffer. */
        if (tty.ptrbuf >= rxend)
        {
          state_tty_set(&tty, TTY_PROC);
          rc = RC_EAGAIN;
        }
        else if (tty.echo_pending)
        {
          /* Never read beyond the candidate echo: the response may already be
             queued in the same kernel read buffer. Keep partial echoes outside
             rxbuf so a timeout cannot interpret one as a meter response. */
          rc = conn_read(tty.fd, tty.echo_buf + tty.echo_len,
                         tty.txlen - tty.echo_len);
          if (rc > 0)
          {
            tty.echo_len += rc;
            if (memcmp(tty.echo_buf, tty.txbuf, tty.echo_len) == 0)
            {
              if (tty.echo_len == tty.txlen)
              {
                tty.echo_pending = false;
#ifdef LOG
                logw(5, "tty: discarded local request echo (%u bytes)", tty.echo_len);
#endif
              }
              /* Preserve the original response deadline, even after echo. */
              rc = RC_EAGAIN;
            }
            else
            {
              /* Not an echo. Replay every byte through normal response parsing. */
              memcpy(tty.rxbuf, tty.echo_buf, tty.echo_len);
              rc = tty.echo_len;
              tty.echo_pending = false;
            }
          }
        }
        else
          rc = conn_read(tty.fd, tty.rxbuf + tty.ptrbuf,
                         rxend - tty.ptrbuf);
        if (rc == RC_EAGAIN)
        { /* some tty devices seem to be set as ready to be read by select()
             while no data is available (see #78) */
#ifdef LOG
          logw(5, "tty: read(): no data available");
#endif
        }
        else if (rc <= 0)
        { /* error - make attempt to reinitialize serial port */
#ifdef LOG
          logw(0, "tty: error in read() (%s)", rc ? strerror(errno) : "port closed");
#endif
          tty_reinit();
        }
        else
        {
#ifdef DEBUG
          logw(7, "tty: read %d bytes", rc);
#endif
          if (cfg.is_tcp_upstream)
          {
            unsigned int new_ptr = tty.ptrbuf + rc;
            if (new_ptr >= HDRSIZE)
            {
              unsigned int mbap_len = WORD_RD_BE(tty.rxbuf + MB_LENGTH_H);
              /* Handle truncated 8..11 byte replies for FC 0x06 / FC 0x10 immediately */
              if (cfg.tcp_short_write &&
                  (saved_req_fc == 0x10 || saved_req_fc == 0x06) &&
                  new_ptr >= HDRSIZE + 2 && new_ptr < HDRSIZE + 6 &&
                  tty.rxbuf[HDRSIZE + 1] == saved_req_fc &&
                  mbap_len == 6)
              {
                tty.rxlen = new_ptr;
              }
              else if (mbap_len < 2 || mbap_len > 254)
              {
                /* Invalid MBAP length -> trigger immediate stream resync */
                tty.rxlen = new_ptr;
              }
              else
              {
                unsigned int exp = HDRSIZE + mbap_len;
                tty.rxlen = (exp > TTY_BUFSIZE) ? TTY_BUFSIZE : exp;
              }
            }
          }
          else if (tty.ptrbuf - tty.rxoffset < 3 && tty.ptrbuf - tty.rxoffset + rc >= 3) {
            /* we received more than 3 bytes from header - address, request id and bytes count */
            if (!tty.rxoffset) {
              /* offset is unknown */
              unsigned int i;
              for (i = 0; i + 2 < tty.ptrbuf + rc; i++) {
                if (tty.rxbuf[i] == tty.txbuf[0] && tty.rxbuf[i+1] == tty.txbuf[1]) {
#ifdef DEBUG
                  logw(5, "tty: rx offset is %d", i);
#endif
                  tty.rxoffset = i;
                  break;
                }
              }
              switch (tty.txbuf[1]) {
                case 1:
                case 2:
                case 3:
                case 4:
                case 23: /* FC23 read response length = 5 + byteCount, same as FC3/4 */
                  i = 5 + tty.rxbuf[tty.rxoffset + 2];
                  break;
                default:
                  i = tty.rxlen;
                  break;
              }
              if (i + tty.rxoffset > TTY_BUFSIZE)
                i = TTY_BUFSIZE - tty.rxoffset;
              if (i != tty.rxlen) {
#ifdef DEBUG
                logw(5, "tty: rx len changed from %d to %d", tty.rxlen, i);
#endif
                tty.rxlen = i;
              }
            }
          }
          tty.ptrbuf += rc;
          logw(5, "tty: read %d bytes of %d, offset %d", tty.ptrbuf, tty.rxlen + tty.rxoffset, tty.rxoffset);
          if (tty.ptrbuf >= MIN(tty.rxlen + tty.rxoffset, TTY_BUFSIZE))
            state_tty_set(&tty, TTY_PROC);
        }
      }
      else if (tty.state != TTY_PROC)
      { /* drop unexpected tty data */
        rc = conn_read(tty.fd, tty.rxbuf, BUFSIZE);
        if (rc == RC_EAGAIN)
        { /* some tty devices seem to be set as ready to be read by select()
             while no data is available (see #78) */
#ifdef LOG
          logw(5, "tty: read(): no data available");
#endif
        }
        else if (rc <= 0)
        { /* error - make attempt to reinitialize serial port */
#ifdef LOG
          logw(0, "tty: error in read() (%s)", rc ? strerror(errno) : "port closed");
#endif
          tty_reinit();
        }
#ifdef DEBUG
        else {
          logw(7, "tty: dropped %d bytes", rc);
        }
#endif
      }
    }
    if (tty.state == TTY_PROC) {
      int ok_p = 0;
#ifdef DEBUG
      logw(5, "tty: response read (total %d bytes, offset %d bytes)", tty.ptrbuf, tty.rxoffset);
#endif
      if (ACTCONN_GONE())
      { /* client closed the connection while its request was in flight,
           nobody waits for this response: drop it, don't retry */
        logw(5, "tty: response dropped, client connection is gone");
        state_tty_set(&tty, TTY_PAUSE);
      }
      else if ((ok_p = cfg.is_tcp_upstream
                  ? tcp_upstream_validate_and_fix(&tty, actconn)
                  : conn_tty_resp_valid(&tty)) < 0)
      { /* TCP upstream: complete frame of another transaction (late reply to
           an earlier request that timed out): drop it, keep waiting */
        logw(5, "tty: stale upstream frame dropped (%d bytes)", tty.ptrbuf);
        state_tty_set(&tty, TTY_RESP);
        tty.rxlen = HDRSIZE;
      }
      else if (ok_p)
      { /* received response is correct, make OpenMODBUS response */
#ifdef DEBUG
        logw(5, "tty: response is correct");
        t[0] = '\0';
        for (i = 0; i < tty.ptrbuf; i++) {
          sprintf(v, "[%2.2x]", tty.rxbuf[i]);
          strncat(t, v, 1024-strlen(t));
        }
        logw(9, "tty: response: %s", t);
#endif
        if (cfg.is_tcp_upstream) {
          (void)memcpy((void *)actconn->buf, (void *)tty.rxbuf, tty.ptrbuf);
          reg_filter_log_frame("RSP", tty.rxbuf, tty.ptrbuf);
        } else {
          (void)memcpy((void *)(actconn->buf + HDRSIZE),
                       (void *)(tty.rxbuf + tty.rxoffset), tty.ptrbuf - CRCSIZE - tty.rxoffset);
          WORD_WR_BE(actconn->buf + MB_LENGTH_H, tty.ptrbuf - CRCSIZE - tty.rxoffset);
          reg_filter_log_frame("RSP", tty.rxbuf + tty.rxoffset, tty.ptrbuf - tty.rxoffset);
        }
        /* switch connection to response state */
        state_conn_set(actconn, CONN_RESP);
        /* make inter-request pause */
        state_tty_set(&tty, TTY_PAUSE);
      } else {
        /* received response is incomplete or CRC failed */
#ifdef DEBUG
        t[0] = '\0';
        for (i = 0; i < tty.ptrbuf; i++) {
          sprintf(v, "[%2.2x]", tty.rxbuf[i]);
          strncat(t, v, 1024-strlen(t));
        }
        logw(5, "tty: response is incorrect: %s", t);
#endif
        if (!tty.trynum) {
          if (cfg.is_tcp_upstream) upstream_drop();
          logw(3, "tty: response is incorrect (%d of %d bytes, offset %d), return error", tty.ptrbuf,
            tty.rxoffset + tty.rxlen, tty.rxoffset);
          if (actconn != NULL && !actconn_aborted) {
            modbus_ex_write(actconn->buf, MB_EX_CRC);
            /* switch connection to response state */
            state_conn_set(actconn, CONN_RESP);
          }
          /* make inter-request pause */
          state_tty_set(&tty, TTY_PAUSE);
        } else { /* retry request */
#ifdef DEBUG
          logw(5, "tty: attempt to retry request (%u of %u)",
                 cfg.maxtry - tty.trynum + 1, cfg.maxtry);
#endif
          state_tty_set(&tty, TTY_RQST);
        }
      }
    }

    if (rc == 0)
      continue;	/* timeout caused, we will do select() again */

    /* processing data on the sockets */
    len = queue.len;
    curconn = queue.beg;
    while (len--)
    {
      switch (curconn->state)
      {
        case CONN_HEADER:
        case CONN_RQST_FUNC:
        case CONN_RQST_NVAL:
        case CONN_RQST_TAIL:
          if (FD_ISSET(curconn->sd, &sdsetrd))
          {
            rc = conn_read(curconn->sd,
                           curconn->buf + curconn->ctr,
                           curconn->read_len - curconn->ctr);
            if (rc <= 0)
            { /* error - drop this connection and go to next queue element */
              curconn = conn_close(curconn);
              break;
            }
            curconn->ctr += rc;
            if (curconn->state == CONN_HEADER)
              if (curconn->ctr >= MB_UNIT_ID)
              { /* header received completely */
                if (modbus_check_header(curconn->buf) != RC_OK)
                { /* header is damaged, drop connection */
                  curconn = conn_close(curconn);
                  break;
                }
                state_conn_set(curconn, CONN_RQST_FUNC);
              }
            if (curconn->state == CONN_RQST_FUNC)
              if (curconn->ctr >= MB_DATA)
              {
                /* check request function code */
                unsigned char fc = MB_FRAME(curconn->buf, MB_FCODE);
#ifdef DEBUG
                logw(7, "conn[%s]: read request fc %d", curconn->remote_addr, fc);
#endif
                switch (fc)
                {
                  case 1: /* Read Coil Status */
                  case 2: /* Read Input Status */
                  case 3: /* Read Holding Registers */
                  case 4: /* Read Input Registers */
                  case 5: /* Force Single Coil */
                  case 6: /* Preset Single Register */
                  {
                    /* set data length for requests with fixed length */
                    conn_fix_request_header_len(curconn, 6);
                    state_conn_set(curconn, CONN_RQST_TAIL);
                  }
                    break;
                  case 15: /* Force Multiple Coils */
                  case 16: /* Preset Multiple Registers */
                    /* will read number of registers/coils to compute request data length */
                    state_conn_set(curconn, CONN_RQST_NVAL);
                    break;
                  default:
                    /* unknown function code, will rely on data length from header */
                    state_conn_set(curconn, CONN_RQST_TAIL);
                    break;
                }
              }
            if (curconn->state == CONN_RQST_NVAL)
              if (curconn->ctr >= MB_DATA_NBYTES)
              {
                /* compute request data length for fc 15/16 */
                unsigned int len = 0;
                switch (MB_FRAME(curconn->buf, MB_FCODE))
                {
                  case 15: /* Force Multiple Coils */
                    len = 7 + (MB_FRAME(curconn->buf, MB_DATA_NVAL_H) * 256 +
                        MB_FRAME(curconn->buf, MB_DATA_NVAL_L) + 7) / 8;
                    break;
                  case 16: /* Preset Multiple Registers */
                    len = 7 + MB_FRAME(curconn->buf, MB_DATA_NVAL_L) * 2;
                    break;
                }
                if (len == 0 || len > BUFSIZE - 2)
                { /* invalid request data length, drop connection */
                  curconn = conn_close(curconn);
                  break;
                }
                conn_fix_request_header_len(curconn, len);
                state_conn_set(curconn, CONN_RQST_TAIL);
              }
            if (curconn->state == CONN_RQST_TAIL)
              if (curconn->ctr >= HDRSIZE + MB_FRAME(curconn->buf, MB_LENGTH_L))
              { /* ### frame received completely ### */
#ifdef DEBUG
                t[0] = '\0';
                int i;
                for (i = MB_UNIT_ID; i < curconn->ctr; i++) {
                  sprintf(v, "[%2.2x]", curconn->buf[i]);
                  strncat(t, v, 1024-strlen(t));
                }
                logw(5, "conn[%s]: request: %s", curconn->remote_addr, t);
#endif
                state_conn_set(curconn, CONN_TTY);
                if (tty.state == TTY_READY)
                  conn_tty_start(&tty, curconn);
              }
          }
          break;
        case CONN_RESP:
          if (FD_ISSET(curconn->sd, &sdsetwr))
          {
            rc = conn_write(curconn->sd,
                            curconn->buf + curconn->ctr,
                            MB_FRAME(curconn->buf, MB_LENGTH_L) +
                            HDRSIZE - curconn->ctr, 0);
            if (rc <= 0)
            { /* error - drop this connection and go to next queue element */
              curconn = conn_close(curconn);
              break;
            }
            curconn->ctr += rc;
            if (curconn->ctr == (MB_FRAME(curconn->buf, MB_LENGTH_L) + HDRSIZE))
              state_conn_set(curconn, CONN_HEADER);
          }
          break;
      } /* switch (curconn->state) */
      curconn = queue_next_elem(&queue, curconn);
    } /* while (len--) */
  } /* while (TRUE) */

  /* XXX some cleanup must be here */
}

/*
 * Fix request header length field, if needed
 * Parameters: CONN - ptr to connection
 *             LEN - expected request data length
 * Return: none
 */
void
conn_fix_request_header_len(conn_t *conn, unsigned char len)
{
  if (MB_FRAME(conn->buf, MB_LENGTH_L) != len)
  {
#ifdef DEBUG
    logw(5, "conn[%s]: request data len changed from %d to %d",
         conn->remote_addr, MB_FRAME(conn->buf, MB_LENGTH_L), len);
#endif
    MB_FRAME(conn->buf, MB_LENGTH_L) = len;
  }
}


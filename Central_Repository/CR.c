//------------------------------------------------------------------------------------//
                            //DBIN CENTRAL REPOSITORY Program//
//------------------------------------------------------------------------------------//

// ===== BEGIN DBIN COMMON =====
// Everything between the BEGIN and END markers is identical in Super_User/SU.c,
// Normal_User/NU.c and Central_Repository/CR.c, so that each program stays a
// single self-contained file. If you change this block, make the same change in
// all three files: tests/check_common.sh fails when the copies differ.
//
// Protocol overview (version DBIN2)
//   UDP control messages, one datagram each: "DBIN2 <VERB> <token>"
//     SU -> NU/CR  TABLE      followed by one IP per line: NUs, then the CR, then the SU.
//                             Re-sent every few seconds so late or restarted nodes can join.
//     NU/CR -> SU  JOIN       answer to TABLE
//     NU -> SU     LEAVE      the Normal User is exiting
//     SU -> NU/CR  TERMINATE  shut down (kall)
//   TCP requests on DATA_PORT, one per connection. Request line:
//     "DBIN2 <token> <VERB> <args>"
//     PUT <size> <filename>  -> "GO", then <size> bytes and "END <crc32>",
//                               then "OK ..." once the copy is verified (or "ERR <reason>")
//     GET <filename>         -> "OK <size>", <size> bytes, "END <crc32>"; the client
//                               answers "ACK" (CR then deletes its copy) or "NAK"
//     LIST ALL|MINE          -> "OK <length>" followed by <length> bytes of text
//     CLEARDB                -> "OK <summary>"
//   Every node only talks to addresses in the IP table, and every message carries
//   the session token the Super User generated, so stray or spoofed packets from
//   outside the session are ignored.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// ---- Protocol and ports ----
#define DBIN_PROTO "DBIN2"
#define NU_CTRL_PORT 8100   // UDP: Normal User receives the IP table and the terminate signal
#define CR_CTRL_PORT 8101   // UDP: Central Repository receives the IP table and the terminate signal
#define SU_CTRL_PORT 8102   // UDP: Super User receives JOIN and LEAVE
#define DATA_PORT 9000      // TCP: every node's file and request server

#define MAX_NODES 50                    // Normal Users
#define MAX_TABLE_SIZE (MAX_NODES + 2)  // plus the CR and the SU
#define MAX_IP_LENGTH INET_ADDRSTRLEN
#define MAX_FILENAME_LENGTH 255
#define MAX_PATH_LENGTH 1024
#define MAX_LINE_LENGTH 1024
#define MAX_DATAGRAM 4096
#define MAX_LIST_BYTES (16 * 1024 * 1024)
#define MAX_ERROR_LENGTH 256
#define TOKEN_LENGTH 32
#define CHUNK_SIZE 65536
#define IO_TIMEOUT_SEC 30
#define CONNECT_TIMEOUT_SEC 5
#define MAX_ACTIVE_CONNECTIONS 16
#define TABLE_RESEND_SEC 3
#define SHUTDOWN_WAIT_SEC 10

// ---- Shared state ----
// The IP table lists the Normal Users first, then the CR, then the SU.
char G_IP_TABLE[MAX_TABLE_SIZE][MAX_IP_LENGTH];
int G_NUM_NODES = 0;
char G_TOKEN[TOKEN_LENGTH + 1] = "";  // session token chosen by the Super User
char G_BIND_IP[MAX_IP_LENGTH] = "";   // optional local address from DBIN_BIND_IP
volatile sig_atomic_t G_EXIT_REQUEST = 0;
pthread_mutex_t G_PRINT_MUTEX = PTHREAD_MUTEX_INITIALIZER;
bool G_PROMPT_ACTIVE = false;
pthread_mutex_t G_ACTIVE_MUTEX = PTHREAD_MUTEX_INITIALIZER;
int G_ACTIVE_CONNECTIONS = 0;

// Implemented by each program: serves one TCP request whose sender is in the
// IP table and whose session token has been checked.
void handle_request(int fd, const char* peer_ip, const char* verb, char* args);

// ---- Output ----
// Prints one message without garbling the "> " prompt or other threads' output.
__attribute__((format(printf, 1, 2)))
void log_msg(const char* fmt, ...)
{
  va_list ap;
  pthread_mutex_lock(&G_PRINT_MUTEX);
  if (G_PROMPT_ACTIVE) printf("\n");
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
  if (G_PROMPT_ACTIVE) printf("> ");
  fflush(stdout);
  pthread_mutex_unlock(&G_PRINT_MUTEX);
}

void set_prompt(bool active)
{
  pthread_mutex_lock(&G_PRINT_MUTEX);
  G_PROMPT_ACTIVE = active;
  if (active)
  {
    printf("> ");
    fflush(stdout);
  }
  pthread_mutex_unlock(&G_PRINT_MUTEX);
}

void sleep_ms(int ms)
{
  struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
  nanosleep(&ts, NULL);
}

// ---- Text helpers ----
void trim_whitespace(char* str)
{
  if (!str) return;
  size_t len = strlen(str);
  while (len > 0 && isspace((unsigned char)str[len - 1])) str[--len] = '\0';
  size_t start = 0;
  while (str[start] && isspace((unsigned char)str[start])) start++;
  if (start > 0) memmove(str, str + start, len - start + 1);
}

const char* path_basename(const char* path)
{
  const char* slash = strrchr(path, '/');
  return slash ? slash + 1 : path;
}

// A file name that is safe to use as the last part of a path: no directories,
// no "." or "..", no hidden names (Dbin uses those for temporary files) and no
// control characters.
bool is_valid_filename(const char* name)
{
  size_t len = name ? strlen(name) : 0;
  if (len == 0 || len > MAX_FILENAME_LENGTH || name[0] == '.') return false;
  for (size_t i = 0; i < len; i++)
  {
    unsigned char c = (unsigned char)name[i];
    if (c == '/' || c == '\\' || c < 0x20 || c == 0x7f) return false;
  }
  return true;
}

// Writes the canonical dotted form of an IPv4 address into out
// (MAX_IP_LENGTH bytes). Returns false if the text is not an IPv4 address.
bool normalize_ipv4(const char* text, char* out)
{
  struct in_addr addr;
  if (!text || inet_pton(AF_INET, text, &addr) != 1) return false;
  return inet_ntop(AF_INET, &addr, out, MAX_IP_LENGTH) != NULL;
}

bool parse_size(const char* text, long long* out)
{
  if (!text || !isdigit((unsigned char)text[0])) return false;
  char* end = NULL;
  errno = 0;
  long long value = strtoll(text, &end, 10);
  if (errno != 0 || *end != '\0' || value < 0) return false;
  *out = value;
  return true;
}

// Parses an "OK <size>" reply.
bool parse_ok_size(const char* reply, long long* size)
{
  return strncmp(reply, "OK ", 3) == 0 && parse_size(reply + 3, size);
}

// ---- IP table and roles ----
int table_index(const char* ip)
{
  for (int i = 0; i < G_NUM_NODES; i++)
  {
    if (strcmp(G_IP_TABLE[i], ip) == 0) return i;
  }
  return -1;
}

bool is_ip_in_table(const char* ip) { return table_index(ip) >= 0; }
const char* su_ip(void) { return G_IP_TABLE[G_NUM_NODES - 1]; }
const char* cr_ip(void) { return G_IP_TABLE[G_NUM_NODES - 2]; }
bool is_su_ip(const char* ip) { return G_NUM_NODES >= 2 && table_index(ip) == G_NUM_NODES - 1; }
bool is_cr_ip(const char* ip) { return G_NUM_NODES >= 2 && table_index(ip) == G_NUM_NODES - 2; }

bool is_nu_ip(const char* ip)
{
  int index = table_index(ip);
  return index >= 0 && index < G_NUM_NODES - 2;
}

const char* role_of(const char* ip)
{
  if (is_su_ip(ip)) return "Super User";
  if (is_cr_ip(ip)) return "Central Repository";
  if (is_nu_ip(ip)) return "Normal User";
  return "unknown node";
}

// Normalizes the address the user typed into out and checks that it belongs
// to the expected role. Prints the reason and returns false otherwise.
bool check_target(const char* typed_ip, bool (*has_role)(const char*), const char* role_name, char* out)
{
  if (!normalize_ipv4(typed_ip, out))
  {
    log_msg("Error: '%s' is not a valid IPv4 address.", typed_ip);
    return false;
  }
  if (!is_ip_in_table(out))
  {
    log_msg("Error: IP '%s' is not in the network.", out);
    return false;
  }
  if (!has_role(out))
  {
    log_msg("Error: %s is the %s's address, not a %s's.", out, role_of(out), role_name);
    return false;
  }
  return true;
}

// ---- Session token ----
bool generate_token(char* out)
{
  unsigned char raw[TOKEN_LENGTH / 2];
  int fd = open("/dev/urandom", O_RDONLY);
  if (fd < 0) return false;
  ssize_t got = read(fd, raw, sizeof(raw));
  close(fd);
  if (got != (ssize_t)sizeof(raw)) return false;
  for (size_t i = 0; i < sizeof(raw); i++) snprintf(out + 2 * i, 3, "%02x", raw[i]);
  out[TOKEN_LENGTH] = '\0';
  return true;
}

// ---- CRC-32, used to verify every transferred file ----
static uint32_t CRC_TABLE[256];
static pthread_once_t CRC_ONCE = PTHREAD_ONCE_INIT;

static void crc32_init(void)
{
  for (uint32_t i = 0; i < 256; i++)
  {
    uint32_t c = i;
    for (int k = 0; k < 8; k++) c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    CRC_TABLE[i] = c;
  }
}

uint32_t crc32_update(uint32_t crc, const unsigned char* buf, size_t len)
{
  pthread_once(&CRC_ONCE, crc32_init);
  crc = ~crc;
  for (size_t i = 0; i < len; i++) crc = CRC_TABLE[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
  return ~crc;
}

// ---- Low-level I/O ----
bool send_all(int fd, const void* buf, size_t len)
{
  const char* p = buf;
  while (len > 0)
  {
    ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    len -= (size_t)n;
  }
  return true;
}

bool write_all(int fd, const void* buf, size_t len)
{
  const char* p = buf;
  while (len > 0)
  {
    ssize_t n = write(fd, p, len);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    len -= (size_t)n;
  }
  return true;
}

bool recv_exact(int fd, void* buf, size_t len)
{
  char* p = buf;
  while (len > 0)
  {
    ssize_t n = recv(fd, p, len, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    len -= (size_t)n;
  }
  return true;
}

// Sends one protocol line; the trailing newline is added here.
__attribute__((format(printf, 2, 3)))
bool send_line(int fd, const char* fmt, ...)
{
  char line[MAX_LINE_LENGTH + 1];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, MAX_LINE_LENGTH, fmt, ap);
  va_end(ap);
  if (n < 0 || n >= MAX_LINE_LENGTH) return false;
  line[n] = '\n';
  return send_all(fd, line, (size_t)n + 1);
}

// Reads one protocol line (without the newline). Fails on overlong lines.
bool recv_line(int fd, char* buf, size_t size)
{
  size_t used = 0;
  while (used + 1 < size)
  {
    char c;
    ssize_t n = recv(fd, &c, 1, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    if (c == '\n')
    {
      buf[used] = '\0';
      return true;
    }
    buf[used++] = c;
  }
  return false;
}

// ---- Sockets ----
bool fill_address(struct sockaddr_in* addr, const char* ip, int port)
{
  memset(addr, 0, sizeof(*addr));
  addr->sin_family = AF_INET;
  addr->sin_port = htons((uint16_t)port);
  if (!ip)
  {
    addr->sin_addr.s_addr = htonl(INADDR_ANY);
    return true;
  }
  return inet_pton(AF_INET, ip, &addr->sin_addr) == 1;
}

void set_io_timeouts(int fd)
{
  struct timeval tv = { IO_TIMEOUT_SEC, 0 };
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

// A socket for outgoing traffic. With DBIN_BIND_IP set it uses that address,
// so several nodes can share one machine (see tests/e2e.sh).
int open_client_socket(int type)
{
  int fd = socket(AF_INET, type, 0);
  if (fd < 0 || !G_BIND_IP[0]) return fd;
  struct sockaddr_in local;
  fill_address(&local, G_BIND_IP, 0);
  if (bind(fd, (struct sockaddr*)&local, sizeof(local)) < 0)
  {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }
  return fd;
}

// A bound UDP socket, or a listening TCP socket, on the given port.
int open_server_socket(int type, int port)
{
  int fd = socket(AF_INET, type, 0);
  if (fd < 0) return -1;
  if (type == SOCK_STREAM)
  {
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  }
  struct sockaddr_in addr;
  fill_address(&addr, G_BIND_IP[0] ? G_BIND_IP : NULL, port);
  if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || (type == SOCK_STREAM && listen(fd, 16) < 0))
  {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }
  return fd;
}

// Connects with a timeout, so an offline node does not hang the prompt.
int connect_to(const char* ip, int port)
{
  struct sockaddr_in addr;
  if (!fill_address(&addr, ip, port))
  {
    errno = EINVAL;
    return -1;
  }
  int fd = open_client_socket(SOCK_STREAM);
  if (fd < 0) return -1;
  int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
  if (rc < 0 && errno == EINPROGRESS)
  {
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval tv = { CONNECT_TIMEOUT_SEC, 0 };
    rc = select(fd + 1, NULL, &wfds, NULL, &tv);
    if (rc == 0)
    {
      errno = ETIMEDOUT;
      rc = -1;
    }
    else if (rc > 0)
    {
      int err = 0;
      socklen_t len = sizeof(err);
      getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
      if (err != 0)
      {
        errno = err;
        rc = -1;
      }
      else rc = 0;
    }
  }
  if (rc < 0)
  {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }
  fcntl(fd, F_SETFL, flags);
  set_io_timeouts(fd);
  return fd;
}

bool send_udp(const char* ip, int port, const char* msg)
{
  struct sockaddr_in addr;
  if (!fill_address(&addr, ip, port)) return false;
  int fd = open_client_socket(SOCK_DGRAM);
  if (fd < 0) return false;
  size_t len = strlen(msg);
  ssize_t sent = sendto(fd, msg, len, 0, (struct sockaddr*)&addr, sizeof(addr));
  close(fd);
  return sent == (ssize_t)len;
}

bool send_control(const char* ip, int port, const char* verb)
{
  char msg[128];
  snprintf(msg, sizeof(msg), "%s %s %s", DBIN_PROTO, verb, G_TOKEN);
  return send_udp(ip, port, msg);
}

// Waits up to one second for a datagram. Returns its length, or -1 if none.
ssize_t recv_datagram(int sock, char* buf, size_t size, char* sender_ip)
{
  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(sock, &rfds);
  struct timeval tv = { 1, 0 };
  if (select(sock + 1, &rfds, NULL, NULL, &tv) <= 0) return -1;
  struct sockaddr_in from;
  socklen_t from_len = sizeof(from);
  ssize_t len = recvfrom(sock, buf, size - 1, 0, (struct sockaddr*)&from, &from_len);
  if (len < 0) return -1;
  buf[len] = '\0';
  inet_ntop(AF_INET, &from.sin_addr, sender_ip, MAX_IP_LENGTH);
  return len;
}

// ---- Control messages ----
// Reads the "DBIN2 <VERB> <token>" first line of a control datagram.
bool parse_control_header(const char* msg, char* verb, size_t verb_size, char* token)
{
  char line[128];
  size_t len = strcspn(msg, "\n");
  if (len >= sizeof(line)) return false;
  memcpy(line, msg, len);
  line[len] = '\0';
  char* save = NULL;
  char* proto = strtok_r(line, " ", &save);
  char* v = strtok_r(NULL, " ", &save);
  char* t = strtok_r(NULL, " ", &save);
  if (!proto || !v || !t || strtok_r(NULL, " ", &save) || strcmp(proto, DBIN_PROTO) != 0) return false;
  if (strlen(v) >= verb_size || strlen(t) != TOKEN_LENGTH) return false;
  strcpy(verb, v);
  strcpy(token, t);
  return true;
}

// Parses a TABLE message. It is only valid when sent from the SU address it
// names, and when every entry is a distinct IPv4 address.
bool parse_table_message(const char* msg, const char* sender_ip, char table[][MAX_IP_LENGTH], int* count, char* token)
{
  char verb[16];
  if (!parse_control_header(msg, verb, sizeof(verb), token) || strcmp(verb, "TABLE") != 0) return false;
  const char* p = strchr(msg, '\n');
  int n = 0;
  while (p && *p)
  {
    p++;
    size_t len = strcspn(p, "\n");
    if (len > 0)
    {
      char ip[64];
      if (len >= sizeof(ip) || n >= MAX_TABLE_SIZE) return false;
      memcpy(ip, p, len);
      ip[len] = '\0';
      if (!normalize_ipv4(ip, table[n])) return false;
      for (int i = 0; i < n; i++)
      {
        if (strcmp(table[i], table[n]) == 0) return false;
      }
      n++;
    }
    p += len;
  }
  if (n < 2 || strcmp(table[n - 1], sender_ip) != 0) return false;
  *count = n;
  return true;
}

// NU and CR: waits for the first valid IP table from the Super User, then joins.
bool wait_for_table(int ctrl_sock)
{
  char buf[MAX_DATAGRAM];
  while (!G_EXIT_REQUEST)
  {
    char sender[MAX_IP_LENGTH];
    if (recv_datagram(ctrl_sock, buf, sizeof(buf), sender) <= 0) continue;
    char table[MAX_TABLE_SIZE][MAX_IP_LENGTH];
    char token[TOKEN_LENGTH + 1];
    int count = 0;
    if (!parse_table_message(buf, sender, table, &count, token))
    {
      log_msg("Ignored an invalid control message from %s.", sender);
      continue;
    }
    memcpy(G_IP_TABLE, table, sizeof(table));
    G_NUM_NODES = count;
    memcpy(G_TOKEN, token, sizeof(G_TOKEN));
    send_control(su_ip(), SU_CTRL_PORT, "JOIN");
    return true;
  }
  return false;
}

// NU and CR: answers repeated IP tables and obeys the terminate signal. Only
// messages from the Super User carrying this session's token are accepted.
void* node_control_thread(void* arg)
{
  int sock = *(int*)arg;
  bool warned_new_session = false;
  char buf[MAX_DATAGRAM];
  while (!G_EXIT_REQUEST)
  {
    char sender[MAX_IP_LENGTH], verb[16], token[TOKEN_LENGTH + 1];
    if (recv_datagram(sock, buf, sizeof(buf), sender) <= 0) continue;
    if (!is_su_ip(sender) || !parse_control_header(buf, verb, sizeof(verb), token))
    {
      log_msg("SECURITY: ignored a control message from %s.", sender);
      continue;
    }
    if (strcmp(token, G_TOKEN) != 0)
    {
      if (strcmp(verb, "TABLE") != 0)
      {
        log_msg("SECURITY: ignored a %s message with a wrong session token from %s.", verb, sender);
      }
      else if (!warned_new_session)
      {
        log_msg("The Super User started a new session. Restart this program to join it.");
        warned_new_session = true;
      }
      continue;
    }
    if (strcmp(verb, "TABLE") == 0) send_control(su_ip(), SU_CTRL_PORT, "JOIN");
    else if (strcmp(verb, "TERMINATE") == 0)
    {
      log_msg("Termination signal received from the Super User. Shutting down.");
      G_EXIT_REQUEST = 1;
    }
  }
  return NULL;
}

// ---- File transfer ----
// Streams exactly size bytes of file, followed by the "END <crc32>" trailer.
bool send_file_body(int fd, FILE* file, long long size)
{
  unsigned char buf[CHUNK_SIZE];
  uint32_t crc = 0;
  long long left = size;
  while (left > 0)
  {
    size_t want = left < CHUNK_SIZE ? (size_t)left : CHUNK_SIZE;
    size_t got = fread(buf, 1, want, file);
    if (got == 0) return false;  // read error, or the file shrank while sending
    crc = crc32_update(crc, buf, got);
    if (!send_all(fd, buf, got)) return false;
    left -= (long long)got;
  }
  return send_line(fd, "END %08x", (unsigned)crc);
}

// Moves a finished temporary file to dir/name without ever overwriting an
// existing file. With unique set, a taken name becomes "name (1).ext",
// "name (2).ext" and so on; otherwise a taken name is an error.
bool finalize_file(const char* tmp_path, const char* dir, const char* name, bool unique, char* final_path, size_t final_size, char* err)
{
  const char* dot = strrchr(name, '.');
  size_t stem = (dot && dot != name) ? (size_t)(dot - name) : strlen(name);
  for (int copy = 0; copy < 1000; copy++)
  {
    int n = copy == 0
      ? snprintf(final_path, final_size, "%s/%s", dir, name)
      : snprintf(final_path, final_size, "%s/%.*s (%d)%s", dir, (int)stem, name, copy, name + stem);
    if (n < 0 || (size_t)n >= final_size)
    {
      snprintf(err, MAX_ERROR_LENGTH, "file name too long");
      return false;
    }
    int reserved = open(final_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (reserved >= 0)
    {
      close(reserved);
      if (rename(tmp_path, final_path) == 0) return true;
      snprintf(err, MAX_ERROR_LENGTH, "cannot save the file: %s", strerror(errno));
      unlink(final_path);
      return false;
    }
    if (errno != EEXIST)
    {
      snprintf(err, MAX_ERROR_LENGTH, "cannot save the file: %s", strerror(errno));
      return false;
    }
    if (!unique)
    {
      snprintf(err, MAX_ERROR_LENGTH, "a file with that name already exists");
      return false;
    }
  }
  snprintf(err, MAX_ERROR_LENGTH, "too many files with that name");
  return false;
}

// Receives size bytes plus the checksum trailer into a temporary file in dir,
// and only gives it its real name once the size and checksum are verified.
// A failed transfer leaves nothing behind.
bool recv_file_body(int fd, const char* dir, const char* name, long long size, bool unique, char* final_path, size_t final_size, char* err)
{
  if (mkdir(dir, 0755) < 0 && errno != EEXIST)
  {
    snprintf(err, MAX_ERROR_LENGTH, "cannot create folder '%s': %s", dir, strerror(errno));
    return false;
  }
  char tmp_path[MAX_PATH_LENGTH];
  snprintf(tmp_path, sizeof(tmp_path), "%s/.dbin-XXXXXX", dir);
  int out = mkstemp(tmp_path);
  if (out < 0)
  {
    snprintf(err, MAX_ERROR_LENGTH, "cannot create a file in '%s': %s", dir, strerror(errno));
    return false;
  }
  fchmod(out, 0644);

  unsigned char buf[CHUNK_SIZE];
  uint32_t crc = 0;
  long long left = size;
  bool ok = true;
  while (ok && left > 0)
  {
    size_t want = left < CHUNK_SIZE ? (size_t)left : CHUNK_SIZE;
    ssize_t n = recv(fd, buf, want, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0)
    {
      snprintf(err, MAX_ERROR_LENGTH, "connection lost after %lld of %lld bytes", size - left, size);
      ok = false;
    }
    else if (!write_all(out, buf, (size_t)n))
    {
      snprintf(err, MAX_ERROR_LENGTH, "cannot write the file: %s", strerror(errno));
      ok = false;
    }
    else
    {
      crc = crc32_update(crc, buf, (size_t)n);
      left -= n;
    }
  }
  if (ok)
  {
    char trailer[64];
    unsigned int expected = 0;
    if (!recv_line(fd, trailer, sizeof(trailer)) || sscanf(trailer, "END %8x", &expected) != 1)
    {
      snprintf(err, MAX_ERROR_LENGTH, "the checksum never arrived");
      ok = false;
    }
    else if (expected != crc)
    {
      snprintf(err, MAX_ERROR_LENGTH, "checksum mismatch: the file was corrupted in transit");
      ok = false;
    }
  }
  if (ok && fsync(out) < 0)
  {
    snprintf(err, MAX_ERROR_LENGTH, "cannot write the file: %s", strerror(errno));
    ok = false;
  }
  if (close(out) < 0 && ok)
  {
    snprintf(err, MAX_ERROR_LENGTH, "cannot write the file: %s", strerror(errno));
    ok = false;
  }
  if (ok) ok = finalize_file(tmp_path, dir, name, unique, final_path, final_size, err);
  if (!ok) unlink(tmp_path);
  return ok;
}

// Splits PUT arguments "<size> <filename>". The name may contain spaces.
bool parse_put_args(char* args, long long* size, char** name)
{
  char* save = NULL;
  char* size_text = strtok_r(args, " ", &save);
  char* file_name = strtok_r(NULL, "", &save);
  if (!size_text || !file_name || !parse_size(size_text, size) || !is_valid_filename(file_name)) return false;
  *name = file_name;
  return true;
}

// SU and NU: answers a PUT by saving the file into dir under a free name.
void receive_incoming_file(int fd, const char* peer_ip, char* args, const char* dir)
{
  long long size = 0;
  char* name = NULL;
  if (!parse_put_args(args, &size, &name))
  {
    send_line(fd, "ERR malformed request or invalid file name");
    return;
  }
  if (!send_line(fd, "GO")) return;
  char final_path[MAX_PATH_LENGTH], err[MAX_ERROR_LENGTH];
  if (!recv_file_body(fd, dir, name, size, true, final_path, sizeof(final_path), err))
  {
    send_line(fd, "ERR %s", err);
    log_msg("Receiving '%s' from %s failed: %s", name, peer_ip, err);
    return;
  }
  send_line(fd, "OK saved");
  log_msg("Received '%s' (%lld bytes) from %s %s, saved as '%s'.", name, size, role_of(peer_ip), peer_ip, final_path);
}

// ---- Client requests (SU and NU) ----
void report_reply_error(const char* peer_ip, const char* reply)
{
  if (strncmp(reply, "ERR ", 4) == 0) log_msg("Rejected by %s: %s", peer_ip, reply + 4);
  else log_msg("Unexpected reply from %s: %s", peer_ip, reply);
}

// Opens a connection and sends a request line. Prints the reason on failure.
__attribute__((format(printf, 2, 3)))
int open_request(const char* dest_ip, const char* fmt, ...)
{
  char request[MAX_LINE_LENGTH];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(request, sizeof(request), fmt, ap);
  va_end(ap);
  if (n < 0 || (size_t)n >= sizeof(request))
  {
    log_msg("Request too long.");
    return -1;
  }
  int fd = connect_to(dest_ip, DATA_PORT);
  if (fd < 0)
  {
    log_msg("Cannot connect to %s: %s. Is Dbin running there?", dest_ip, strerror(errno));
    return -1;
  }
  if (!send_line(fd, "%s %s %s", DBIN_PROTO, G_TOKEN, request))
  {
    log_msg("Lost the connection to %s.", dest_ip);
    close(fd);
    return -1;
  }
  return fd;
}

// Sends a local file. Returns true once the receiver confirmed a verified copy.
bool put_file(const char* dest_ip, const char* filepath)
{
  struct stat st;
  if (stat(filepath, &st) < 0)
  {
    log_msg("Cannot read '%s': %s", filepath, strerror(errno));
    return false;
  }
  if (!S_ISREG(st.st_mode))
  {
    log_msg("'%s' is not a regular file.", filepath);
    return false;
  }
  const char* name = path_basename(filepath);
  if (!is_valid_filename(name))
  {
    log_msg("'%s' cannot be sent: a file name must not start with '.' or contain control characters.", name);
    return false;
  }
  FILE* file = fopen(filepath, "rb");
  if (!file)
  {
    log_msg("Cannot open '%s': %s", filepath, strerror(errno));
    return false;
  }
  log_msg("Sending '%s' (%lld bytes) to %s...", name, (long long)st.st_size, dest_ip);
  int fd = open_request(dest_ip, "PUT %lld %s", (long long)st.st_size, name);
  bool ok = false;
  if (fd >= 0)
  {
    char reply[MAX_LINE_LENGTH];
    if (!recv_line(fd, reply, sizeof(reply))) log_msg("Transfer to %s failed: connection lost.", dest_ip);
    else if (strcmp(reply, "GO") != 0) report_reply_error(dest_ip, reply);
    else if (!send_file_body(fd, file, st.st_size) || !recv_line(fd, reply, sizeof(reply)))
      log_msg("Transfer to %s failed: connection lost or the file could not be read.", dest_ip);
    else if (strncmp(reply, "OK", 2) != 0) report_reply_error(dest_ip, reply);
    else
    {
      ok = true;
      log_msg("Delivered '%s' to %s (checksum verified).", name, dest_ip);
    }
    close(fd);
  }
  fclose(file);
  return ok;
}

// fdel: stores the file on the Central Repository, then removes the local copy.
void deposit_file(const char* repo_ip, const char* filepath)
{
  if (!put_file(repo_ip, filepath))
  {
    log_msg("Your local copy of '%s' was kept.", filepath);
    return;
  }
  if (remove(filepath) == 0) log_msg("Removed the local copy '%s'. Use fback to get it back.", filepath);
  else log_msg("Warning: the file is stored, but the local copy '%s' could not be removed: %s", filepath, strerror(errno));
}

// fback: downloads one of your files from the Central Repository into dir.
// The repository deletes its copy only after this side confirms a verified file.
bool fetch_file(const char* repo_ip, const char* name, const char* dir)
{
  if (!is_valid_filename(name))
  {
    log_msg("'%s' is not a valid file name.", name);
    return false;
  }
  int fd = open_request(repo_ip, "GET %s", name);
  if (fd < 0) return false;
  char reply[MAX_LINE_LENGTH];
  long long size = 0;
  if (!recv_line(fd, reply, sizeof(reply)))
  {
    log_msg("Lost the connection to %s.", repo_ip);
    close(fd);
    return false;
  }
  if (!parse_ok_size(reply, &size))
  {
    report_reply_error(repo_ip, reply);
    close(fd);
    return false;
  }
  char final_path[MAX_PATH_LENGTH], err[MAX_ERROR_LENGTH];
  if (!recv_file_body(fd, dir, name, size, true, final_path, sizeof(final_path), err))
  {
    send_line(fd, "NAK");
    log_msg("Retrieving '%s' failed: %s. The file stays in the Central Repository.", name, err);
    close(fd);
    return false;
  }
  send_line(fd, "ACK");
  if (recv_line(fd, reply, sizeof(reply)) && strncmp(reply, "OK", 2) == 0)
    log_msg("Retrieved '%s' (%lld bytes) as '%s'. It was removed from the Central Repository.", name, size, final_path);
  else
    log_msg("Retrieved '%s' as '%s', but the Central Repository did not confirm removing its copy.", name, final_path);
  close(fd);
  return true;
}

// fsee (scope ALL) and seemyfiles (scope MINE).
bool list_repository(const char* repo_ip, const char* scope)
{
  int fd = open_request(repo_ip, "LIST %s", scope);
  if (fd < 0) return false;
  char reply[MAX_LINE_LENGTH];
  long long size = 0;
  bool ok = false;
  if (!recv_line(fd, reply, sizeof(reply))) log_msg("Lost the connection to %s.", repo_ip);
  else if (!parse_ok_size(reply, &size)) report_reply_error(repo_ip, reply);
  else if (size > MAX_LIST_BYTES) log_msg("The file list from %s is too large to show.", repo_ip);
  else
  {
    char* text = malloc((size_t)size + 1);
    if (text && recv_exact(fd, text, (size_t)size))
    {
      text[size] = '\0';
      log_msg("--- Central Repository files ---\n%s--------------------------------", text);
      ok = true;
    }
    else log_msg("Lost the connection to %s.", repo_ip);
    free(text);
  }
  close(fd);
  return ok;
}

// ---- TCP server ----
typedef struct { int fd; char peer[MAX_IP_LENGTH]; } connection_info;

void* connection_thread(void* arg)
{
  connection_info* conn = arg;
  char line[MAX_LINE_LENGTH];
  if (recv_line(conn->fd, line, sizeof(line)))
  {
    char empty[1] = "";
    char* save = NULL;
    char* proto = strtok_r(line, " ", &save);
    char* token = strtok_r(NULL, " ", &save);
    char* verb = strtok_r(NULL, " ", &save);
    char* args = strtok_r(NULL, "", &save);
    if (!proto || strcmp(proto, DBIN_PROTO) != 0)
    {
      send_line(conn->fd, "ERR unsupported protocol: every node must run the same Dbin version");
    }
    else if (!token || strcmp(token, G_TOKEN) != 0)
    {
      log_msg("SECURITY: rejected a request with a wrong session token from %s.", conn->peer);
      send_line(conn->fd, "ERR invalid session token");
    }
    else if (!verb) send_line(conn->fd, "ERR malformed request");
    else handle_request(conn->fd, conn->peer, verb, args ? args : empty);
  }
  close(conn->fd);
  free(conn);
  pthread_mutex_lock(&G_ACTIVE_MUTEX);
  G_ACTIVE_CONNECTIONS--;
  pthread_mutex_unlock(&G_ACTIVE_MUTEX);
  return NULL;
}

// Accepts connections from nodes in the IP table, one thread per connection.
void* data_server_thread(void* arg)
{
  int server = *(int*)arg;
  while (!G_EXIT_REQUEST)
  {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(server, &rfds);
    struct timeval tv = { 1, 0 };
    if (select(server + 1, &rfds, NULL, NULL, &tv) <= 0) continue;
    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    int fd = accept(server, (struct sockaddr*)&addr, &addr_len);
    if (fd < 0) continue;
    char peer[MAX_IP_LENGTH];
    inet_ntop(AF_INET, &addr.sin_addr, peer, sizeof(peer));
    if (!is_ip_in_table(peer))
    {
      log_msg("SECURITY: refused a connection from %s, which is not in the network.", peer);
      close(fd);
      continue;
    }
    set_io_timeouts(fd);
    pthread_mutex_lock(&G_ACTIVE_MUTEX);
    bool busy = G_ACTIVE_CONNECTIONS >= MAX_ACTIVE_CONNECTIONS;
    if (!busy) G_ACTIVE_CONNECTIONS++;
    pthread_mutex_unlock(&G_ACTIVE_MUTEX);
    if (busy)
    {
      send_line(fd, "ERR busy, try again shortly");
      close(fd);
      continue;
    }
    connection_info* conn = malloc(sizeof(*conn));
    pthread_t tid;
    if (conn)
    {
      conn->fd = fd;
      memcpy(conn->peer, peer, sizeof(peer));
    }
    if (!conn || pthread_create(&tid, NULL, connection_thread, conn) != 0)
    {
      free(conn);
      close(fd);
      pthread_mutex_lock(&G_ACTIVE_MUTEX);
      G_ACTIVE_CONNECTIONS--;
      pthread_mutex_unlock(&G_ACTIVE_MUTEX);
      continue;
    }
    pthread_detach(tid);
  }
  return NULL;
}

// Gives transfers that are still running a chance to finish before exiting.
void wait_for_connections(int seconds)
{
  for (int i = 0; i < seconds * 10; i++)
  {
    pthread_mutex_lock(&G_ACTIVE_MUTEX);
    int active = G_ACTIVE_CONNECTIONS;
    pthread_mutex_unlock(&G_ACTIVE_MUTEX);
    if (active == 0) return;
    if (i == 0) log_msg("Waiting for %d transfer(s) to finish...", active);
    sleep_ms(100);
  }
  log_msg("Some transfers did not finish in time and were abandoned.");
}

// ---- Process setup ----
void handle_exit_signal(int sig)
{
  (void)sig;
  G_EXIT_REQUEST = 1;
}

void install_signal_handlers(void)
{
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = handle_exit_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  signal(SIGPIPE, SIG_IGN);
}

// DBIN_BIND_IP makes the program use one specific local address. It is meant
// for running several nodes on one machine (for example 127.0.0.2, 127.0.0.3).
bool load_bind_ip(void)
{
  const char* env = getenv("DBIN_BIND_IP");
  if (!env || !*env) return true;
  if (!normalize_ipv4(env, G_BIND_IP))
  {
    fprintf(stderr, "DBIN_BIND_IP='%s' is not a valid IPv4 address.\n", env);
    return false;
  }
  printf("Using local address %s (from DBIN_BIND_IP).\n", G_BIND_IP);
  return true;
}

// Reads one line from the terminal without stdio buffering, waking up every
// second to notice a shutdown. Returns false on end of input or shutdown.
bool read_input_line(char* buf, size_t size)
{
  size_t used = 0;
  bool too_long = false;
  while (!G_EXIT_REQUEST)
  {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(STDIN_FILENO, &rfds);
    struct timeval tv = { 1, 0 };
    int rc = select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);
    if (rc < 0 && errno != EINTR) return false;
    if (rc <= 0) continue;
    char c;
    ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0 || c == '\n')
    {
      if (n <= 0 && used == 0) return false;
      buf[used] = '\0';
      if (too_long)
      {
        log_msg("That line is too long and was ignored.");
        buf[0] = '\0';
      }
      return true;
    }
    if (used + 1 < size) buf[used++] = c;
    else too_long = true;
  }
  return false;
}
// ===== END DBIN COMMON =====

// ---- Central Repository ----
#include <sqlite3.h>

#define DB_FILE "repository.db"
#define STORAGE_DIR "cr_data_storage"   // files live in STORAGE_DIR/<owner_ip>/<filename>
#define CLAIM_KEY_LENGTH (MAX_IP_LENGTH + MAX_FILENAME_LENGTH + 2)

sqlite3* G_DB = NULL;
pthread_mutex_t G_DB_MUTEX = PTHREAD_MUTEX_INITIALIZER;

// Files that are being sent back to their owner right now ("<owner_ip>/<name>"),
// so that two fback requests cannot hand out the same file twice.
char G_CLAIMS[MAX_ACTIVE_CONNECTIONS][CLAIM_KEY_LENGTH];
pthread_mutex_t G_CLAIMS_MUTEX = PTHREAD_MUTEX_INITIALIZER;

// ---- Storage paths ----
bool owner_dir_path(const char* owner, char* out, size_t size)
{
  int n = snprintf(out, size, "%s/%s", STORAGE_DIR, owner);
  return n >= 0 && (size_t)n < size;
}

bool stored_file_path(const char* owner, const char* name, char* out, size_t size)
{
  int n = snprintf(out, size, "%s/%s/%s", STORAGE_DIR, owner, name);
  return n >= 0 && (size_t)n < size;
}

// ---- Database ----
bool initialize_database(const char* db_name)
{
  if (sqlite3_open(db_name, &G_DB) != SQLITE_OK)
  {
    fprintf(stderr, "DB Error: %s\n", sqlite3_errmsg(G_DB));
    return false;
  }
  sqlite3_busy_timeout(G_DB, 5000);
  char* err_msg = NULL;
  const char* sql = "CREATE TABLE IF NOT EXISTS StoredFiles (id INTEGER PRIMARY KEY, filename TEXT NOT NULL, owner_ip TEXT NOT NULL, UNIQUE(filename, owner_ip));";
  if (sqlite3_exec(G_DB, sql, NULL, NULL, &err_msg) != SQLITE_OK)
  {
    fprintf(stderr, "SQL error: %s\n", err_msg);
    sqlite3_free(err_msg);
    return false;
  }
  printf("Database initialized.\n");
  return true;
}

// Runs a statement with (filename, owner_ip) parameters. With want_row, it
// reports whether a row came back; otherwise whether the statement completed.
// changes, if given, receives the number of rows changed.
bool db_run(const char* sql, const char* name, const char* owner, bool want_row, int* changes)
{
  bool ok = false;
  sqlite3_stmt* stmt = NULL;
  pthread_mutex_lock(&G_DB_MUTEX);
  if (sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK)
  {
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, owner, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    ok = want_row ? rc == SQLITE_ROW : rc == SQLITE_DONE;
    if (!want_row && !ok) log_msg("Database error: %s", sqlite3_errmsg(G_DB));
    if (changes) *changes = sqlite3_changes(G_DB);
  }
  else log_msg("Database error: %s", sqlite3_errmsg(G_DB));
  sqlite3_finalize(stmt);
  pthread_mutex_unlock(&G_DB_MUTEX);
  return ok;
}

bool db_has_record(const char* name, const char* owner)
{
  return db_run("SELECT 1 FROM StoredFiles WHERE filename = ? AND owner_ip = ?;", name, owner, true, NULL);
}

bool db_insert_record(const char* name, const char* owner)
{
  return db_run("INSERT INTO StoredFiles (filename, owner_ip) VALUES (?, ?);", name, owner, false, NULL);
}

bool db_delete_record(const char* name, const char* owner)
{
  return db_run("DELETE FROM StoredFiles WHERE filename = ? AND owner_ip = ?;", name, owner, false, NULL);
}

// ---- Retrieval claims ----
bool claim_file(const char* owner, const char* name)
{
  char key[CLAIM_KEY_LENGTH];
  snprintf(key, sizeof(key), "%s/%s", owner, name);
  int free_slot = -1;
  pthread_mutex_lock(&G_CLAIMS_MUTEX);
  for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++)
  {
    if (G_CLAIMS[i][0] == '\0')
    {
      if (free_slot < 0) free_slot = i;
    }
    else if (strcmp(G_CLAIMS[i], key) == 0)
    {
      pthread_mutex_unlock(&G_CLAIMS_MUTEX);
      return false;
    }
  }
  if (free_slot >= 0) memcpy(G_CLAIMS[free_slot], key, sizeof(key));
  pthread_mutex_unlock(&G_CLAIMS_MUTEX);
  return free_slot >= 0;
}

void release_claim(const char* owner, const char* name)
{
  char key[CLAIM_KEY_LENGTH];
  snprintf(key, sizeof(key), "%s/%s", owner, name);
  pthread_mutex_lock(&G_CLAIMS_MUTEX);
  for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++)
  {
    if (strcmp(G_CLAIMS[i], key) == 0) G_CLAIMS[i][0] = '\0';
  }
  pthread_mutex_unlock(&G_CLAIMS_MUTEX);
}

// ---- Growable text buffer for file listings ----
typedef struct { char* data; size_t len; size_t cap; bool failed; } text_buffer;

__attribute__((format(printf, 2, 3)))
void text_append(text_buffer* text, const char* fmt, ...)
{
  if (text->failed) return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (n < 0)
  {
    text->failed = true;
    return;
  }
  size_t needed = text->len + (size_t)n + 1;
  if (needed > text->cap)
  {
    size_t cap = text->cap ? text->cap : 1024;
    while (cap < needed) cap *= 2;
    char* data = realloc(text->data, cap);
    if (!data)
    {
      text->failed = true;
      return;
    }
    text->data = data;
    text->cap = cap;
  }
  va_start(ap, fmt);
  vsnprintf(text->data + text->len, text->cap - text->len, fmt, ap);
  va_end(ap);
  text->len += (size_t)n;
}

// ---- Walking the storage folder ----
typedef void (*stored_file_fn)(const char* owner, const char* name, const char* path, void* ctx);

// Calls fn for every stored file (STORAGE_DIR/<owner_ip>/<name>). Temporary
// files from unfinished uploads are skipped, or deleted when remove_temp is set.
void walk_storage(stored_file_fn fn, void* ctx, bool remove_temp)
{
  DIR* top = opendir(STORAGE_DIR);
  if (!top) return;
  struct dirent* owner_entry;
  while ((owner_entry = readdir(top)) != NULL)
  {
    char owner[MAX_IP_LENGTH], owner_dir[MAX_PATH_LENGTH];
    if (!normalize_ipv4(owner_entry->d_name, owner) || strcmp(owner, owner_entry->d_name) != 0) continue;
    if (!owner_dir_path(owner, owner_dir, sizeof(owner_dir))) continue;
    DIR* dir = opendir(owner_dir);
    if (!dir) continue;
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL)
    {
      char path[MAX_PATH_LENGTH];
      struct stat st;
      if (!stored_file_path(owner, entry->d_name, path, sizeof(path)) || lstat(path, &st) < 0 || !S_ISREG(st.st_mode)) continue;
      if (strncmp(entry->d_name, ".dbin-", 6) == 0)
      {
        if (remove_temp) unlink(path);
        continue;
      }
      if (is_valid_filename(entry->d_name)) fn(owner, entry->d_name, path, ctx);
    }
    closedir(dir);
  }
  closedir(top);
}

void remove_stored_file(const char* owner, const char* name, const char* path, void* ctx)
{
  (void)owner;
  (void)name;
  if (unlink(path) == 0) (*(int*)ctx)++;
}

void adopt_stored_file(const char* owner, const char* name, const char* path, void* ctx)
{
  (void)path;
  int changes = 0;
  if (db_run("INSERT OR IGNORE INTO StoredFiles (filename, owner_ip) VALUES (?, ?);", name, owner, false, &changes) && changes > 0)
  {
    (*(int*)ctx)++;
  }
}

// Moves files stored by older versions as STORAGE_DIR/<ip>_<name> into the
// STORAGE_DIR/<ip>/<name> layout, which also allows 255-character names.
int migrate_legacy_files(void)
{
  int migrated = 0;
  DIR* top = opendir(STORAGE_DIR);
  if (!top) return 0;
  struct dirent* entry;
  while ((entry = readdir(top)) != NULL)
  {
    const char* underscore = strchr(entry->d_name, '_');
    if (!underscore || underscore - entry->d_name >= MAX_IP_LENGTH) continue;
    char owner[MAX_IP_LENGTH], typed[MAX_IP_LENGTH];
    memcpy(typed, entry->d_name, (size_t)(underscore - entry->d_name));
    typed[underscore - entry->d_name] = '\0';
    const char* name = underscore + 1;
    if (!normalize_ipv4(typed, owner) || strcmp(owner, typed) != 0 || !is_valid_filename(name)) continue;

    char old_path[MAX_PATH_LENGTH], owner_dir[MAX_PATH_LENGTH], new_path[MAX_PATH_LENGTH];
    struct stat st;
    int n = snprintf(old_path, sizeof(old_path), "%s/%s", STORAGE_DIR, entry->d_name);
    if (n < 0 || (size_t)n >= sizeof(old_path) || lstat(old_path, &st) < 0 || !S_ISREG(st.st_mode)) continue;
    if (!owner_dir_path(owner, owner_dir, sizeof(owner_dir)) || !stored_file_path(owner, name, new_path, sizeof(new_path))) continue;
    mkdir(owner_dir, 0755);
    if (lstat(new_path, &st) == 0) continue;  // never overwrite
    if (rename(old_path, new_path) == 0) migrated++;
  }
  closedir(top);
  return migrated;
}

// Makes the database and the storage folder agree after a crash, an older
// version's cleardb, or a manual change: files without a record get one, and
// records without a file are dropped. Nothing is deleted from disk.
bool reconcile_storage(void)
{
  if (mkdir(STORAGE_DIR, 0755) < 0 && errno != EEXIST)
  {
    fprintf(stderr, "Cannot create '%s': %s\n", STORAGE_DIR, strerror(errno));
    return false;
  }
  int migrated = migrate_legacy_files();
  int adopted = 0;
  walk_storage(adopt_stored_file, &adopted, true);

  size_t count = 0, cap = 0;
  sqlite3_int64* missing = NULL;
  sqlite3_stmt* stmt = NULL;
  pthread_mutex_lock(&G_DB_MUTEX);
  if (sqlite3_prepare_v2(G_DB, "SELECT id, filename, owner_ip FROM StoredFiles;", -1, &stmt, NULL) == SQLITE_OK)
  {
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
      char path[MAX_PATH_LENGTH];
      struct stat st;
      const char* name = (const char*)sqlite3_column_text(stmt, 1);
      const char* owner = (const char*)sqlite3_column_text(stmt, 2);
      if (name && owner && stored_file_path(owner, name, path, sizeof(path)) && stat(path, &st) == 0) continue;
      if (count == cap)
      {
        cap = cap ? cap * 2 : 16;
        sqlite3_int64* grown = realloc(missing, cap * sizeof(*missing));
        if (!grown) break;
        missing = grown;
      }
      missing[count++] = sqlite3_column_int64(stmt, 0);
    }
  }
  sqlite3_finalize(stmt);
  for (size_t i = 0; i < count; i++)
  {
    if (sqlite3_prepare_v2(G_DB, "DELETE FROM StoredFiles WHERE id = ?;", -1, &stmt, NULL) == SQLITE_OK)
    {
      sqlite3_bind_int64(stmt, 1, missing[i]);
      sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt);
  }
  pthread_mutex_unlock(&G_DB_MUTEX);
  free(missing);

  if (migrated || adopted || count)
  {
    printf("Storage check: moved %d file(s) to the new layout, added %d record(s) for files on disk, dropped %zu record(s) whose file was missing.\n",
           migrated, adopted, count);
  }
  return true;
}

// ---- Requests ----
// fdel: stores a file for its sender. A name that is already stored for the
// same owner is refused, so a deposit can never overwrite an earlier one.
void handle_store(int fd, const char* owner, char* args)
{
  long long size = 0;
  char* name = NULL;
  char owner_dir[MAX_PATH_LENGTH];
  if (!parse_put_args(args, &size, &name) || !owner_dir_path(owner, owner_dir, sizeof(owner_dir)))
  {
    send_line(fd, "ERR malformed request or invalid file name");
    return;
  }
  if (db_has_record(name, owner))
  {
    send_line(fd, "ERR '%s' is already stored for you; retrieve it with fback first", name);
    return;
  }
  if (!send_line(fd, "GO")) return;
  char final_path[MAX_PATH_LENGTH], err[MAX_ERROR_LENGTH];
  if (!recv_file_body(fd, owner_dir, name, size, false, final_path, sizeof(final_path), err))
  {
    send_line(fd, "ERR %s", err);
    log_msg("Storing '%s' from %s failed: %s", name, owner, err);
    return;
  }
  if (!db_insert_record(name, owner))
  {
    unlink(final_path);
    send_line(fd, "ERR the repository database could not record the file");
    return;
  }
  send_line(fd, "OK stored");
  log_msg("Stored '%s' (%lld bytes) for %s %s.", name, size, role_of(owner), owner);
}

// fback: sends a file back to its owner, and deletes it only after the owner
// confirms that it received a verified copy.
void handle_retrieve(int fd, const char* owner, const char* name)
{
  char path[MAX_PATH_LENGTH];
  if (!is_valid_filename(name) || !stored_file_path(owner, name, path, sizeof(path)))
  {
    send_line(fd, "ERR invalid file name");
    return;
  }
  if (!claim_file(owner, name))
  {
    send_line(fd, "ERR '%s' is already being retrieved", name);
    return;
  }
  FILE* file = NULL;
  struct stat st;
  if (!db_has_record(name, owner)) send_line(fd, "ERR no file named '%s' is stored for you", name);
  else if (!(file = fopen(path, "rb")) || fstat(fileno(file), &st) < 0) send_line(fd, "ERR the stored copy of '%s' cannot be read", name);
  else
  {
    char reply[MAX_LINE_LENGTH];
    long long size = (long long)st.st_size;
    if (send_line(fd, "OK %lld", size) && send_file_body(fd, file, size) && recv_line(fd, reply, sizeof(reply)) && strcmp(reply, "ACK") == 0)
    {
      db_delete_record(name, owner);
      if (unlink(path) < 0 && errno != ENOENT) log_msg("Could not delete '%s' from disk: %s", path, strerror(errno));
      send_line(fd, "OK removed");
      log_msg("Returned '%s' (%lld bytes) to %s %s and removed it from the repository.", name, size, role_of(owner), owner);
    }
    else log_msg("Returning '%s' to %s did not complete; the file was kept.", name, owner);
  }
  if (file) fclose(file);
  release_claim(owner, name);
}

// fsee (ALL, Super User only) and seemyfiles (MINE).
void handle_list(int fd, const char* peer_ip, const char* scope)
{
  bool all = strcmp(scope, "ALL") == 0;
  if (!all && strcmp(scope, "MINE") != 0)
  {
    send_line(fd, "ERR malformed request");
    return;
  }
  if (all && !is_su_ip(peer_ip))
  {
    send_line(fd, "ERR only the Super User can see every stored file");
    return;
  }
  text_buffer text = { NULL, 0, 0, false };
  sqlite3_stmt* stmt = NULL;
  const char* sql = all
    ? "SELECT filename, owner_ip FROM StoredFiles ORDER BY owner_ip, filename;"
    : "SELECT filename, owner_ip FROM StoredFiles WHERE owner_ip = ? ORDER BY filename;";
  pthread_mutex_lock(&G_DB_MUTEX);
  if (sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK)
  {
    if (!all) sqlite3_bind_text(stmt, 1, peer_ip, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
      const char* name = (const char*)sqlite3_column_text(stmt, 0);
      const char* owner = (const char*)sqlite3_column_text(stmt, 1);
      if (!name || !owner) continue;
      char path[MAX_PATH_LENGTH], size_text[32] = "missing";
      struct stat st;
      if (stored_file_path(owner, name, path, sizeof(path)) && stat(path, &st) == 0)
      {
        snprintf(size_text, sizeof(size_text), "%lld bytes", (long long)st.st_size);
      }
      text_append(&text, "File: %-40s | Size: %16s | Owner: %s\n", name, size_text, owner);
    }
  }
  else text.failed = true;
  sqlite3_finalize(stmt);
  pthread_mutex_unlock(&G_DB_MUTEX);

  if (!text.failed && text.len == 0) text_append(&text, "No files found.\n");
  if (text.failed) send_line(fd, "ERR the file list could not be built");
  else if (send_line(fd, "OK %zu", text.len)) send_all(fd, text.data, text.len);
  free(text.data);
}

// cleardb (Super User only): deletes every record and every stored file.
void handle_cleardb(int fd, const char* peer_ip, const char* args)
{
  if (!is_su_ip(peer_ip))
  {
    send_line(fd, "ERR only the Super User can clear the repository");
    return;
  }
  if (args[0] != '\0')
  {
    send_line(fd, "ERR malformed request");
    return;
  }
  int records = 0, files = 0;
  bool ok = true;
  char* err_msg = NULL;
  pthread_mutex_lock(&G_DB_MUTEX);
  if (sqlite3_exec(G_DB, "DELETE FROM StoredFiles;", NULL, NULL, &err_msg) == SQLITE_OK) records = sqlite3_changes(G_DB);
  else
  {
    log_msg("Failed to clear records: %s", err_msg);
    sqlite3_free(err_msg);
    ok = false;
  }
  if (ok) walk_storage(remove_stored_file, &files, false);
  pthread_mutex_unlock(&G_DB_MUTEX);

  if (!ok)
  {
    send_line(fd, "ERR the repository database could not be cleared");
    return;
  }
  send_line(fd, "OK removed %d record(s) and %d file(s)", records, files);
  log_msg("Repository cleared by the Super User: %d record(s) and %d file(s) removed.", records, files);
}

void handle_request(int fd, const char* peer_ip, const char* verb, char* args)
{
  if (!is_nu_ip(peer_ip) && !is_su_ip(peer_ip)) send_line(fd, "ERR the Central Repository only serves the Super User and Normal Users");
  else if (strcmp(verb, "PUT") == 0) handle_store(fd, peer_ip, args);
  else if (strcmp(verb, "GET") == 0) handle_retrieve(fd, peer_ip, args);
  else if (strcmp(verb, "LIST") == 0) handle_list(fd, peer_ip, args);
  else if (strcmp(verb, "CLEARDB") == 0) handle_cleardb(fd, peer_ip, args);
  else send_line(fd, "ERR unknown request '%s'", verb);
}

int main(void)
{
  install_signal_handlers();
  if (!load_bind_ip()) return EXIT_FAILURE;
  printf("Running Central Repository.\n");
  if (!initialize_database(DB_FILE) || !reconcile_storage()) return EXIT_FAILURE;

  int ctrl_sock = open_server_socket(SOCK_DGRAM, CR_CTRL_PORT);
  if (ctrl_sock < 0)
  {
    fprintf(stderr, "Cannot use UDP port %d: %s. Is another Central Repository running?\n", CR_CTRL_PORT, strerror(errno));
    return EXIT_FAILURE;
  }
  int data_sock = open_server_socket(SOCK_STREAM, DATA_PORT);
  if (data_sock < 0)
  {
    fprintf(stderr, "Cannot use TCP port %d: %s. Is another Dbin program running on this machine?\n", DATA_PORT, strerror(errno));
    return EXIT_FAILURE;
  }

  printf("Waiting to receive IP table from Super User...\n");
  fflush(stdout);
  if (wait_for_table(ctrl_sock))
  {
    log_msg("IP Table received from Super User %s (%d Normal User(s)). Repository is online.", su_ip(), G_NUM_NODES - 2);
    pthread_t ctrl_tid, data_tid;
    pthread_create(&ctrl_tid, NULL, node_control_thread, &ctrl_sock);
    pthread_create(&data_tid, NULL, data_server_thread, &data_sock);
    pthread_join(ctrl_tid, NULL);
    pthread_join(data_tid, NULL);
    wait_for_connections(SHUTDOWN_WAIT_SEC);
  }

  close(ctrl_sock);
  close(data_sock);
  pthread_mutex_lock(&G_DB_MUTEX);
  sqlite3_close(G_DB);
  pthread_mutex_unlock(&G_DB_MUTEX);
  printf("Shutting down.\n");
  return 0;
}

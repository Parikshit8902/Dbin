//------------------------------------------------------------------------------------//
                              //DBIN SUPER USER Program//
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

// ---- Super User ----
#define SU_RECV_DIR "su_recv_from_nu"
#define SU_DOWNLOAD_DIR "su_downloads"

bool G_JOINED[MAX_TABLE_SIZE];  // only used by the control thread

int control_port_of(int index)
{
  return index == G_NUM_NODES - 2 ? CR_CTRL_PORT : NU_CTRL_PORT;
}

// The Super User only accepts files from Normal Users.
void handle_request(int fd, const char* peer_ip, const char* verb, char* args)
{
  if (strcmp(verb, "PUT") != 0)
  {
    send_line(fd, "ERR the Super User only accepts files");
    return;
  }
  if (!is_nu_ip(peer_ip))
  {
    send_line(fd, "ERR only Normal Users can send files to the Super User");
    return;
  }
  receive_incoming_file(fd, peer_ip, args, SU_RECV_DIR);
}

// Sends the IP table to every node every few seconds, so a node started late or
// restarted joins on its own, and reports nodes joining and leaving.
void* su_control_thread(void* arg)
{
  int sock = *(int*)arg;
  char table_msg[MAX_DATAGRAM];
  size_t off = (size_t)snprintf(table_msg, sizeof(table_msg), "%s TABLE %s\n", DBIN_PROTO, G_TOKEN);
  for (int i = 0; i < G_NUM_NODES; i++)
  {
    off += (size_t)snprintf(table_msg + off, sizeof(table_msg) - off, "%s\n", G_IP_TABLE[i]);
  }
  int online = 0;
  time_t last_sent = 0;
  char buf[MAX_DATAGRAM];
  while (!G_EXIT_REQUEST)
  {
    time_t now = time(NULL);
    if (now - last_sent >= TABLE_RESEND_SEC)
    {
      for (int i = 0; i < G_NUM_NODES - 1; i++) send_udp(G_IP_TABLE[i], control_port_of(i), table_msg);
      last_sent = now;
    }
    char sender[MAX_IP_LENGTH], verb[16], token[TOKEN_LENGTH + 1];
    if (recv_datagram(sock, buf, sizeof(buf), sender) <= 0) continue;
    int index = table_index(sender);
    if (index < 0 || index == G_NUM_NODES - 1 || !parse_control_header(buf, verb, sizeof(verb), token) || strcmp(token, G_TOKEN) != 0)
    {
      log_msg("SECURITY: ignored a control message from %s.", sender);
      continue;
    }
    if (strcmp(verb, "JOIN") == 0 && !G_JOINED[index])
    {
      G_JOINED[index] = true;
      online++;
      log_msg("%s %s joined (%d of %d nodes online).", role_of(sender), sender, online, G_NUM_NODES - 1);
    }
    else if (strcmp(verb, "LEAVE") == 0 && G_JOINED[index])
    {
      G_JOINED[index] = false;
      online--;
      log_msg("%s %s left (%d of %d nodes online).", role_of(sender), sender, online, G_NUM_NODES - 1);
    }
  }
  return NULL;
}

bool is_local_address(const char* ip)
{
  if (G_BIND_IP[0]) return strcmp(ip, G_BIND_IP) == 0;
  struct ifaddrs* list = NULL;
  if (getifaddrs(&list) < 0) return true;  // cannot check: trust the operator
  bool found = false;
  for (struct ifaddrs* ifa = list; ifa; ifa = ifa->ifa_next)
  {
    if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
    char addr[MAX_IP_LENGTH];
    inet_ntop(AF_INET, &((struct sockaddr_in*)(void*)ifa->ifa_addr)->sin_addr, addr, sizeof(addr));
    if (strcmp(addr, ip) == 0) found = true;
  }
  freeifaddrs(list);
  return found;
}

// Asks until the operator types a valid IPv4 address that is not in the table yet.
bool prompt_ip(const char* prompt, char* out)
{
  char line[MAX_LINE_LENGTH];
  while (true)
  {
    printf("%s", prompt);
    fflush(stdout);
    if (!read_input_line(line, sizeof(line))) return false;
    trim_whitespace(line);
    if (!normalize_ipv4(line, out))
    {
      printf("  '%s' is not a valid IPv4 address. Try again.\n", line);
      continue;
    }
    if (is_ip_in_table(out))
    {
      printf("  %s is already in the table. Every node needs its own address.\n", out);
      continue;
    }
    return true;
  }
}

// Builds the IP table: the Normal Users, then the CR, then this machine.
bool setup_network(void)
{
  char line[MAX_LINE_LENGTH];
  int num_normal_users = -1;
  while (num_normal_users < 0)
  {
    printf("Enter the number of Normal Users (0-%d): ", MAX_NODES);
    fflush(stdout);
    if (!read_input_line(line, sizeof(line))) return false;
    trim_whitespace(line);
    char* end = NULL;
    long value = strtol(line, &end, 10);
    if (line[0] == '\0' || *end != '\0' || value < 0 || value > MAX_NODES)
    {
      printf("  Please enter a whole number from 0 to %d.\n", MAX_NODES);
      continue;
    }
    num_normal_users = (int)value;
  }

  G_NUM_NODES = 0;
  if (num_normal_users > 0) printf("Enter Normal User IP addresses:\n");
  for (int i = 0; i < num_normal_users; i++)
  {
    char prompt[64];
    snprintf(prompt, sizeof(prompt), "  IP of NU %d: ", i + 1);
    if (!prompt_ip(prompt, G_IP_TABLE[G_NUM_NODES])) return false;
    G_NUM_NODES++;
  }
  if (!prompt_ip("Enter Central Repository IP address: ", G_IP_TABLE[G_NUM_NODES])) return false;
  G_NUM_NODES++;
  while (true)
  {
    if (!prompt_ip("Enter this Super User machine's network IP: ", G_IP_TABLE[G_NUM_NODES])) return false;
    if (is_local_address(G_IP_TABLE[G_NUM_NODES])) break;
    printf("  %s is not an address of this machine; the other nodes would ignore the IP table. Try again.\n", G_IP_TABLE[G_NUM_NODES]);
  }
  G_NUM_NODES++;
  printf("Super User IP has been set to: %s\n", su_ip());
  return true;
}

void clear_repository(const char* repo_ip)
{
  int fd = open_request(repo_ip, "CLEARDB");
  if (fd < 0) return;
  char reply[MAX_LINE_LENGTH];
  if (!recv_line(fd, reply, sizeof(reply))) log_msg("Lost the connection to %s.", repo_ip);
  else if (strncmp(reply, "OK ", 3) == 0) log_msg("Central Repository cleared: %s.", reply + 3);
  else report_reply_error(repo_ip, reply);
  close(fd);
}

// kall: tells every Normal User and the CR to shut down. UDP can drop a
// datagram, so the signal is sent three times.
void terminate_all(void)
{
  log_msg("Sending the termination signal to all nodes...");
  for (int round = 0; round < 3; round++)
  {
    for (int i = 0; i < G_NUM_NODES - 1; i++) send_control(G_IP_TABLE[i], control_port_of(i), "TERMINATE");
    sleep_ms(100);
  }
  G_EXIT_REQUEST = 1;
}

void print_help(void)
{
  log_msg("Commands:\n"
          "  fnu <nu_ip> <filepath>     Send a file to a Normal User.\n"
          "  fdel <cr_ip> <filepath>    Store a file on the Central Repository (removes the local copy).\n"
          "  fsee <cr_ip>               List every file stored on the Central Repository.\n"
          "  fback <cr_ip> <filename>   Retrieve one of your stored files (removes it from the CR).\n"
          "  cleardb <cr_ip>            Delete every stored file and record on the Central Repository.\n"
          "  kall                       Shut down every node, then exit.\n"
          "  help                       Show this list.");
}

void run_command(char* line)
{
  char* save = NULL;
  char* command = strtok_r(line, " \t", &save);
  if (!command) return;
  char* ip_arg = strtok_r(NULL, " \t", &save);
  char* rest = strtok_r(NULL, "", &save);
  if (rest)
  {
    trim_whitespace(rest);
    if (!*rest) rest = NULL;
  }
  char target[MAX_IP_LENGTH];

  if (strcmp(command, "fnu") == 0)
  {
    if (!ip_arg || !rest) log_msg("Usage: fnu <nu_ip> <filepath>");
    else if (check_target(ip_arg, is_nu_ip, "Normal User", target)) put_file(target, rest);
  }
  else if (strcmp(command, "fdel") == 0)
  {
    if (!ip_arg || !rest) log_msg("Usage: fdel <cr_ip> <filepath>");
    else if (check_target(ip_arg, is_cr_ip, "Central Repository", target)) deposit_file(target, rest);
  }
  else if (strcmp(command, "fsee") == 0)
  {
    if (!ip_arg || rest) log_msg("Usage: fsee <cr_ip>");
    else if (check_target(ip_arg, is_cr_ip, "Central Repository", target)) list_repository(target, "ALL");
  }
  else if (strcmp(command, "fback") == 0)
  {
    if (!ip_arg || !rest) log_msg("Usage: fback <cr_ip> <filename>");
    else if (check_target(ip_arg, is_cr_ip, "Central Repository", target)) fetch_file(target, rest, SU_DOWNLOAD_DIR);
  }
  else if (strcmp(command, "cleardb") == 0)
  {
    if (!ip_arg || rest) log_msg("Usage: cleardb <cr_ip>");
    else if (check_target(ip_arg, is_cr_ip, "Central Repository", target)) clear_repository(target);
  }
  else if (strcmp(command, "kall") == 0)
  {
    if (ip_arg) log_msg("Usage: kall");
    else terminate_all();
  }
  else if (strcmp(command, "help") == 0) print_help();
  else log_msg("Unknown command: '%s'. Type 'help' to see the commands.", command);
}

int main(void)
{
  install_signal_handlers();
  if (!load_bind_ip()) return EXIT_FAILURE;
  printf("Running Super User.\n\n");

  int ctrl_sock = open_server_socket(SOCK_DGRAM, SU_CTRL_PORT);
  if (ctrl_sock < 0)
  {
    fprintf(stderr, "Cannot use UDP port %d: %s. Is another Super User running?\n", SU_CTRL_PORT, strerror(errno));
    return EXIT_FAILURE;
  }
  int data_sock = open_server_socket(SOCK_STREAM, DATA_PORT);
  if (data_sock < 0)
  {
    fprintf(stderr, "Cannot use TCP port %d: %s. Is another Dbin program running on this machine?\n", DATA_PORT, strerror(errno));
    return EXIT_FAILURE;
  }
  if (!setup_network() || !generate_token(G_TOKEN))
  {
    fprintf(stderr, "Setup did not complete.\n");
    return EXIT_FAILURE;
  }

  printf("\nSending the IP table to all nodes. They join as soon as they are running.\n");
  pthread_t ctrl_tid, data_tid;
  pthread_create(&ctrl_tid, NULL, su_control_thread, &ctrl_sock);
  pthread_create(&data_tid, NULL, data_server_thread, &data_sock);

  print_help();
  char line[MAX_LINE_LENGTH];
  while (!G_EXIT_REQUEST)
  {
    set_prompt(true);
    bool got_line = read_input_line(line, sizeof(line));
    set_prompt(false);
    if (!got_line) break;
    run_command(line);
  }

  log_msg("Shutting down...");
  G_EXIT_REQUEST = 1;
  pthread_join(ctrl_tid, NULL);
  pthread_join(data_tid, NULL);
  wait_for_connections(SHUTDOWN_WAIT_SEC);
  close(ctrl_sock);
  close(data_sock);
  log_msg("Program terminated.");
  return 0;
}

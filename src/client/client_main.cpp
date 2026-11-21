// network headers
#include <arpa/inet.h>
#include <cstdlib>
#include <netinet/in.h>
#include <sys/socket.h>
// poll
#include <sys/eventfd.h>
#include <sys/poll.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int connectServer(const char *, int);

int main(int args, char **argv) {
  if (args < 3) {
    printf("Not enough parameters given\n");
    return -1;
  }
  int port_number;
  char *server_ip;
  server_ip = argv[1];
  port_number = atoi(argv[2]);

  printf("Server ip: %s\nServer port: %d\n", server_ip, port_number);

  int connfd = connectServer(server_ip, port_number);
}

int connectServer(const char *ip, int port) {
  int fd;
  struct sockaddr_in server_sock;
  if ((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    printf("Socket register fail\n");
    return -1;
  }

  memset(&server_sock, 0, sizeof(server_sock));
  server_sock.sin_port = htons(port);
  server_sock.sin_family = AF_INET;

  if (inet_pton(AF_INET, ip, &server_sock.sin_addr) <= 0) {
    printf("Invalid IP\n");
    exit(-1);
  }

  if (connect(fd, (struct sockaddr *)&server_sock, sizeof(server_sock)) < 0) {
    printf("Cannot connect to server\n");
    exit(-1);
  }
  return fd;
}

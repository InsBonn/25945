# Сборка задачи 30.
#
#   make        — собрать ./server и ./client
#   make clean  — удалить бинарники и осиротевший файл сокета
#
# Запуск (два терминала, из этого каталога):
#   Терминал 1:  ./server
#   Терминал 2:  ./client        (текст с клавиатуры, конец — Ctrl-D)
#   Или одной строкой:  printf 'Hello World\n' | ./client
# Сервер печатает текст в ВЕРХНЕМ регистре и завершается сам.

CC = gcc
CFLAGS = -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200112L
# Solaris/Illumos: сокеты лежат в отдельных библиотеках.
# На Linux/BSD эти флаги не нужны и вызовут ошибку линковки — тогда LDFLAGS =
LDFLAGS = -lsocket -lnsl
TARGETS = server client

all: $(TARGETS)

server: server.c
	$(CC) $(CFLAGS) -o server server.c $(LDFLAGS)

client: client.c
	$(CC) $(CFLAGS) -o client client.c $(LDFLAGS)

clean:
	rm -f $(TARGETS) *.o my_socket

.PHONY: all clean

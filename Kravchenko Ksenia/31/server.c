/* ============================================================================
 * Лабораторная работа №31. Связь нескольких процессов через Unix domain socket.
 * ----------------------------------------------------------------------------
 * Вариант задания:
 *   - клиент 1 (первый подключившийся): сервер в конце выводит, СКОЛЬКО
 *     символов переведено в верхний регистр (считаются только реально
 *     изменённые символы, т.е. строчные буквы);
 *   - клиент 2 (второй подключившийся): сервер в конце выводит ВРЕМЯ
 *     перевода (ЧЧ:ММ:СС.ммм);
 *   - остальные клиенты обслуживаются как клиент 1.
 * Сам текст по-прежнему печатается в верхнем регистре, как требует задание.
 *
 * Мультиплексирование - select(2): один процесс обслуживает всех клиентов,
 * ни на ком не застревая. Текст разных клиентов может перемешиваться.
 * ==========================================================================*/

#include <sys/socket.h>   /* socket, bind, listen, accept, AF_UNIX, SOCK_STREAM */
#include <sys/un.h>       /* struct sockaddr_un                                */
#include <sys/select.h>   /* select, fd_set, FD_ZERO, FD_SET, FD_ISSET         */
#include <stdio.h>        /* printf, perror, putchar                           */
#include <stdlib.h>       /* exit                                              */
#include <unistd.h>       /* read, write, close, unlink                        */
#include <ctype.h>        /* toupper                                           */
#include <string.h>       /* memset, strncpy, memchr, memmove                */
#include <errno.h>        /* errno, EINTR, EAGAIN                              */
#include <fcntl.h>        /* fcntl, F_SETFL, O_NONBLOCK                        */
#include <time.h>         /* clock_gettime, localtime, strftime                */

#define SOCKET_PATH "my_socket"   /* путь к файлу сокета            */
#define BUFFER_SIZE 40960         /* буфер на одного клиента        */
#define MAX_CLIENTS 10            /* сколько клиентов обслуживаем   */

/* Состояние одного клиента */
typedef struct {
    int fd;                       /* дескриптор, -1 - слот свободен     */
    char buffer[BUFFER_SIZE];     /* накопительный буфер (недособранные строки) */
    size_t buf_len;               /* сколько байт уже накоплено         */
    int id;                       /* номер: 1, 2, 3... по порядку подключения */
    unsigned long converted;      /* сколько символов реально сменили регистр */
    struct timespec conv_begin;   /* когда начался перевод (первая замена) */
    struct timespec conv_time;    /* когда произошёл последний перевод  */
    int has_conv_time;            /* 1 - была хотя бы одна замена регистра */
} Client;

/* Таблица слотов; fd == -1 означает свободный слот */
static Client clients[MAX_CLIENTS];

/* Номер для следующего подключившегося: 1 - первый клиент, 2 - второй... */
static int next_id = 1;

/* ----------------------------------------------------------------------------
 * Печать отметки времени [ЧЧ:ММ:СС.ммм]
 * --------------------------------------------------------------------------*/
static void print_time_at(const struct timespec *ts) {
    char time_buf[64];
    time_t sec = ts->tv_sec;
    strftime(time_buf, sizeof(time_buf), "%H:%M:%S", localtime(&sec));
    printf("[%s.%03ld] ", time_buf, ts->tv_nsec / 1000000);   /* нс -> мс */
}

static void print_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    print_time_at(&ts);
}

/* Печать только времени, без скобок: ЧЧ:ММ:СС.ммм */
static void print_clock_at(const struct timespec *ts) {
    char time_buf[64];
    time_t sec = ts->tv_sec;
    strftime(time_buf, sizeof(time_buf), "%H:%M:%S", localtime(&sec));
    printf("%s.%03ld", time_buf, ts->tv_nsec / 1000000);
}

/* ----------------------------------------------------------------------------
 * Печать строки в верхнем регистре с подсчётом изменённых символов.
 * Возвращает 1, если хотя бы один символ реально сменил регистр
 * (toupper меняет только строчные буквы; цифры и пробелы не считаются).
 * --------------------------------------------------------------------------*/
static int print_upper(const char *s, size_t len, Client *cl) {
    int any = 0;
    for (size_t j = 0; j < len; j++) {
        char u = (char)toupper((unsigned char)s[j]);
        if (u != s[j]) {
            cl->converted++;
            any = 1;
        }
        putchar(u);
    }
    return any;
}

/* ----------------------------------------------------------------------------
 * Отметить, что произошёл перевод: запоминаем начало (первая замена)
 * и конец (последняя замена). По ним считается длительность перевода.
 * --------------------------------------------------------------------------*/
static void mark_conversion(Client *cl) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    if (!cl->has_conv_time) {
        cl->conv_begin = now;
        cl->has_conv_time = 1;
    }
    cl->conv_time = now;
}

/* Длительность перевода: от conv_begin до conv_time, в микросекундах */
static long conv_duration_us(const Client *cl) {
    long us = (cl->conv_time.tv_sec - cl->conv_begin.tv_sec) * 1000000L
            + (cl->conv_time.tv_nsec - cl->conv_begin.tv_nsec) / 1000L;
    return (us < 0) ? 0 : us;
}

/* ----------------------------------------------------------------------------
 * Итоговый отчёт по клиенту перед закрытием его соединения:
 *   клиент 1 - сколько символов переведено в верхний регистр;
 *   клиент 2 - время перевода;
 *   остальные - как клиент 1.
 * --------------------------------------------------------------------------*/
static void print_report(Client *cl) {
    struct timespec now;

    print_time();

    if (cl->id == 2) {
        /* Клиент 2: время перевода (момент) и его длительность.
           Если замен не было - берём текущее время */
        const struct timespec *ts = &cl->conv_time;
        if (!cl->has_conv_time) {
            clock_gettime(CLOCK_REALTIME, &now);
            ts = &now;
        }
        printf("[Client %d] время перевода: ", cl->id);
        print_clock_at(ts);
        if (cl->has_conv_time) {
            printf(" (занял %ld мкс)", conv_duration_us(cl));
        }
        printf("\n");
    } else {
        /* Клиент 1 (и все остальные): количество переведённых символов */
        printf("[Client %d] переведено в верхний регистр: %lu символов\n",
               cl->id, cl->converted);
    }
}

int main(void) {
    int server_fd, max_fd;
    struct sockaddr_un addr;
    fd_set readfds;               /* набор дескрипторов, готовых к чтению */
    ssize_t num_read;

    /* Все слоты свободны */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].buf_len = 0;
        clients[i].id = 0;
        clients[i].converted = 0;
        clients[i].has_conv_time = 0;
    }

    /* 1. Создаём локальный потоковый сокет */
    server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd == -1) { perror("socket"); exit(1); }

    /* 2. Заполняем адрес и связываем сокет с файлом my_socket.
       unlink убирает файл от прошлого запуска, иначе bind даст EADDRINUSE */
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);
    unlink(SOCKET_PATH);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        perror("bind"); exit(1);
    }
    /* 3. Режим прослушивания (очередь до 5 соединений) */
    if (listen(server_fd, 5) == -1) { perror("listen"); exit(1); }

    /* 4. Неблокирующий accept: когда очередь пуста, сразу -1/EAGAIN */
    fcntl(server_fd, F_SETFL, O_NONBLOCK);
    printf("Task 31 server (select) running...\n");

    /* 5. Главный цикл мультиплексирования */
    while (1) {
        /* Перед каждым select набор собирается заново: select его меняет */
        FD_ZERO(&readfds);
        FD_SET(server_fd, &readfds);            /* ждём новых подключений */
        max_fd = server_fd;

        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd != -1) {
                FD_SET(clients[i].fd, &readfds);        /* ждём данных */
                if (clients[i].fd > max_fd) max_fd = clients[i].fd;
            }
        }

        /* Спим, пока не появится готовый дескриптор; тайм-аута нет */
        if (select(max_fd + 1, &readfds, NULL, NULL, NULL) == -1) {
            if (errno == EINTR) continue;   /* прерывание сигналом - не ошибка */
            perror("select"); exit(1);
        }

        /* Новое соединение */
        if (FD_ISSET(server_fd, &readfds)) {
            int new_fd = accept(server_fd, NULL, NULL);
            if (new_fd != -1) {
                int placed = 0;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].fd == -1) {
                        clients[i].fd = new_fd;
                        clients[i].buf_len = 0;
                        clients[i].converted = 0;
                        clients[i].has_conv_time = 0;
                        clients[i].id = next_id++;   /* 1, 2, 3... */
                        /* Клиентский сокет тоже неблокирующий, чтобы read
                           не завис в основном цикле */
                        fcntl(new_fd, F_SETFL, O_NONBLOCK);
                        placed = 1;
                        break;
                    }
                }
                if (!placed) close(new_fd);   /* все слоты заняты */
            }
        }

        /* Обработка клиентов, у которых есть данные (или EOF) */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd == -1 || !FD_ISSET(clients[i].fd, &readfds)) continue;

            /* Строка не влезла в буфер целиком - печатаем накопленное как
               есть и освобождаем буфер, чтобы не переполнить его */
            if (clients[i].buf_len == BUFFER_SIZE) {
                print_time();
                printf("[Client %d] ", clients[i].id);
                if (print_upper(clients[i].buffer, clients[i].buf_len, &clients[i])) {
                    mark_conversion(&clients[i]);
                }
                putchar('\n');
                clients[i].buf_len = 0;
            }

            /* Читаем сразу в конец накопительного буфера: строка может
               прийти по частям, поэтому недописанное храним между reads */
            num_read = read(clients[i].fd,
                            clients[i].buffer + clients[i].buf_len,
                            BUFFER_SIZE - clients[i].buf_len);

            if (num_read > 0) {
                clients[i].buf_len += (size_t)num_read;

                /* Печатаем только завершённые строки (до '\n'), хвост
                   без перевода строки оставляем до следующего чтения */
                char *line_start = clients[i].buffer;
                char *newline;
                while ((newline = memchr(line_start, '\n',
                           clients[i].buf_len - (size_t)(line_start - clients[i].buffer))) != NULL) {
                    size_t line_len = (size_t)(newline - line_start) + 1;

                    print_time();
                    printf("[Client %d] ", clients[i].id);
                    if (print_upper(line_start, line_len, &clients[i])) {
                        mark_conversion(&clients[i]);
                    }

                    /* Сдвигаем остаток буфера в начало (memmove корректен
                       для перекрывающихся областей) */
                    memmove(line_start, newline + 1,
                            clients[i].buf_len - (size_t)(newline + 1 - clients[i].buffer));
                    clients[i].buf_len -= line_len;
                    line_start = clients[i].buffer;
                }
            } else if (num_read == 0) {
                /* Клиент закрыл соединение. Если осталась недопечатанная
                   строка без '\n' - выводим и её */
                if (clients[i].buf_len > 0) {
                    print_time();
                    printf("[Client %d] ", clients[i].id);
                    if (print_upper(clients[i].buffer, clients[i].buf_len, &clients[i])) {
                        mark_conversion(&clients[i]);
                    }
                    putchar('\n');
                }

                /* Отчёт по клиенту (1 - счётчик, 2 - время) */
                print_report(&clients[i]);

                close(clients[i].fd);
                clients[i].fd = -1;
            } else if (errno != EAGAIN && errno != EINTR) {
                /* Настоящая ошибка чтения - закрываем соединение */
                perror("read");
                close(clients[i].fd);
                clients[i].fd = -1;
            }
        }
    }
    return 0;
}

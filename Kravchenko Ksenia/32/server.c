/* ============================================================================
 * Лабораторная работа №32. Асинхронный ввод-вывод.
 * ----------------------------------------------------------------------------
 * Задание: реализовать задачу 31 (несколько клиентов через Unix domain socket),
 * но вместо select(2)/poll(2) использовать асинхронный ввод-вывод. Взят
 * POSIX AIO: aio_read(3) запускает чтение и сразу возвращает управление,
 * результат забирается через aio_error/aio_return. Ждать готовности
 * дескрипторов не нужно - процесс сам опрашивает состояние операций.
 *
 * Вариант задания:
 *   - клиент 1 (первый подключившийся): в конце выводится, СКОЛЬКО символов
 *     переведено в верхний регистр (только реально изменённые, т.е. строчные);
 *   - клиент 2 (второй подключившийся): в конце выводится ВРЕМЯ перевода
 *     (ЧЧ:ММ:СС.ммм);
 *   - остальные - как клиент 1.
 *
 * Этот файл - сервер.
 * ==========================================================================*/

#include <sys/types.h>    /* ssize_t, time_t                              */
#include <sys/socket.h>   /* socket, bind, listen, accept, AF_UNIX        */
#include <sys/un.h>       /* struct sockaddr_un                           */
#include <aio.h>          /* struct aiocb, aio_read, aio_error, aio_return, aio_cancel */
#include <fcntl.h>        /* fcntl, F_SETFL, O_NONBLOCK                   */
#include <stdio.h>        /* printf, perror                               */
#include <stdlib.h>       /* exit                                         */
#include <unistd.h>       /* close, unlink, usleep                        */
#include <ctype.h>        /* toupper                                      */
#include <string.h>       /* memset, strncpy                              */
#include <errno.h>        /* errno, EINPROGRESS                           */
#include <signal.h>       /* signal, SIGINT, SIGTERM                      */
#include <time.h>         /* clock_gettime, localtime, strftime           */

#define SOCKET_PATH   "my_socket"   /* путь к файлу сокета            */
#define MAX_CLIENTS   20            /* сколько клиентов обслуживаем   */
#define READ_SIZE     1             /* читаем по одному байту за раз  */

/* Один клиент: дескриптор, управляющий блок AIO, байт-приёмник и флаги */
struct client {
    int          fd;            /* дескриптор; -1 - слот свободен          */
    struct aiocb cb;            /* блок управления асинхронной операцией   */
    char         byte;          /* куда aio_read положит прочитанный байт  */
    int          active;        /* 1 - операция запущена, клиент обслуживается */
    int          id;            /* номер: 1, 2, 3... по порядку подключения */
    unsigned long converted;    /* сколько символов реально сменили регистр */
    struct timespec conv_time;  /* время последнего перевода               */
    int          has_conv_time; /* 1 - была хотя бы одна замена регистра   */
};

/* Таблица статическая: aiocb должен жить всё время, пока операция идёт */
static struct client clients[MAX_CLIENTS];

/* Номер для следующего подключившегося */
static int next_id = 1;

/* Последний напечатанный символ был '\n'? Нужно, чтобы отчёт начинался
   с новой строки, даже если клиент не закончил её переводом строки */
static int at_line_start = 1;

/* Отметка времени [ЧЧ:ММ:СС.ммм] перед порцией вывода */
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

/* Печать только времени, без скобок */
static void print_clock_at(const struct timespec *ts) {
    char time_buf[64];
    time_t sec = ts->tv_sec;
    strftime(time_buf, sizeof(time_buf), "%H:%M:%S", localtime(&sec));
    printf("%s.%03ld", time_buf, ts->tv_nsec / 1000000);
}

/* Итоговый отчёт по клиенту перед закрытием соединения:
   клиент 1 - счётчик переведённых символов, клиент 2 - время перевода */
static void print_report(struct client *cl) {
    struct timespec now;

    if (!at_line_start) {   /* отчёт - с новой строки */
        putchar('\n');
        at_line_start = 1;
    }

    print_time();

    if (cl->id == 2) {
        const struct timespec *ts = &cl->conv_time;
        if (!cl->has_conv_time) {
            clock_gettime(CLOCK_REALTIME, &now);
            ts = &now;
        }
        printf("[Client %d] время перевода: ", cl->id);
        print_clock_at(ts);
        printf("\n");
    } else {
        printf("[Client %d] переведено в верхний регистр: %lu символов\n",
               cl->id, cl->converted);
    }
}

/* Обработчик SIGINT/SIGTERM: аккуратно свернуть работу.
   Отменяем незавершённые AIO-операции, закрываем сокеты, удаляем файл
   сокета - иначе после Ctrl-C он останется и следующий bind упадёт */
static void cleanup(int sig) {
    (void)sig;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd != -1) {
            aio_cancel(clients[i].fd, NULL);
            close(clients[i].fd);
        }
    }
    unlink(SOCKET_PATH);
    exit(0);
}

int main(void) {
    int listen_fd, new_fd;
    struct sockaddr_un addr;
    int slot;   /* индекс свободного слота под нового клиента */

    /* Перехватываем сигналы завершения, чтобы убрать файл сокета */
    signal(SIGINT,  cleanup);
    signal(SIGTERM, cleanup);

    /* 1. Сокет, привязка к файлу my_socket, режим прослушивания */
    listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd == -1) { perror("socket"); exit(1); }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);
    unlink(SOCKET_PATH);   /* убрать файл от прошлого запуска */

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        perror("bind"); exit(1);
    }
    if (listen(listen_fd, 10) == -1) { perror("listen"); exit(1); }

    /* 2. Неблокирующий accept: очередь пуста -> сразу -1/EAGAIN */
    fcntl(listen_fd, F_SETFL, O_NONBLOCK);

    printf("Task 32 server (POSIX AIO) running...\n");

    /* 3. Все слоты свободны */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].active = 0;
        clients[i].id = 0;
        clients[i].converted = 0;
        clients[i].has_conv_time = 0;
    }

    /* 4. Основной цикл: принимаем всех, кто пришёл, и проверяем,
       какие асинхронные чтения уже завершились */
    while (1) {
        /* Выгребаем ВСЕ ожидающие соединения, пока accept возвращает
           дескриптор. -1 означает «очередь пуста» (EAGAIN) */
        while ((new_fd = accept(listen_fd, NULL, NULL)) != -1) {
            /* Ищем свободный слот; все заняты - соединение отклоняем */
            for (slot = 0; slot < MAX_CLIENTS; slot++)
                if (clients[slot].fd == -1) break;
            if (slot == MAX_CLIENTS) { close(new_fd); continue; }

            clients[slot].fd          = new_fd;
            clients[slot].active      = 1;
            clients[slot].id          = next_id++;   /* 1, 2, 3... */
            clients[slot].converted   = 0;
            clients[slot].has_conv_time = 0;

            /* Готовим блок управления: откуда читать (aio_fildes), куда
               положить байт (aio_buf) и сколько байт (aio_nbytes).
               memset обязателен - в структуре есть служебные поля */
            memset(&clients[slot].cb, 0, sizeof(struct aiocb));
            clients[slot].cb.aio_fildes = new_fd;
            clients[slot].cb.aio_buf    = &clients[slot].byte;
            clients[slot].cb.aio_nbytes = READ_SIZE;

            /* Запуск асинхронного чтения: возвращает управление сразу,
               не дожидаясь данных. Ошибка - отменяем подключение */
            if (aio_read(&clients[slot].cb) == -1) {
                perror("aio_read");
                close(new_fd);
                clients[slot].fd = -1;
                clients[slot].active = 0;
            }
        }

        /* Проверяем, что успело завершиться у уже подключённых клиентов */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!clients[i].active) continue;

            /* aio_error: EINPROGRESS - операция ещё идёт, 0 - успех,
               иначе код ошибки */
            int err = aio_error(&clients[i].cb);
            if (err == EINPROGRESS) continue;

            /* aio_return: сколько байт прочитано, 0 - конец файла
               (клиент закрыл соединение), -1 - ошибка */
            ssize_t ret = aio_return(&clients[i].cb);

            if (ret == 1) {
                /* Пришёл один байт: переводим в верхний регистр и печатаем */
                char u = (char)toupper((unsigned char)clients[i].byte);

                /* Регистр реально изменился (была строчная буква) - считаем */
                if (u != clients[i].byte) {
                    clients[i].converted++;
                    clock_gettime(CLOCK_REALTIME, &clients[i].conv_time);
                    clients[i].has_conv_time = 1;
                }

                putchar(u);
                at_line_start = (u == '\n');

                /* Сразу запускаем следующее чтение для этого же клиента */
                if (aio_read(&clients[i].cb) == -1) {
                    perror("aio_read");
                    close(clients[i].fd);
                    clients[i].fd = -1;
                    clients[i].active = 0;
                }
            } else {
                /* ret == 0 - клиент закрыл соединение, ret < 0 - ошибка:
                   в обоих случаях печатаем отчёт и освобождаем слот */
                if (ret == 0) print_report(&clients[i]);
                close(clients[i].fd);
                clients[i].fd = -1;
                clients[i].active = 0;
            }
        }

        /* Небольшая пауза, чтобы опрос состояний не занимал процессор
           на 100 %: 1 мс - компромисс между отзывчивостью и нагрузкой */
        usleep(1000);
    }
    return 0;
}

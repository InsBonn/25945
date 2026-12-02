/* ============================================================================
 * Лабораторная работа №32. Асинхронный ввод-вывод (при использовании сигналов).
 * ----------------------------------------------------------------------------
 * Задание: то же, что в задаче 31 (несколько клиентов через Unix domain
 * socket), но вместо select(2)/poll(2) - асинхронный ввод-вывод на сигналах.
 *
 * Как это работает:
 *   1) Сокет переводится в асинхронный режим: процесс назначается
 *      "владельцем" сокета (fcntl F_SETOWN), и ядро само присылает
 *      процессу сигнал SIGIO (= SIGPOLL), когда на сокете появляются
 *      данные или он закрывается.
 *   2) На illumos/Solaris события STREAMS включаются через
 *      ioctl(fd, I_SETSIG, S_INPUT | S_RDNORM | S_HANGUP).
 *      На Linux аналог - флаг O_ASYNC в fcntl(F_SETFL).
 *   3) Обработчик SIGIO НИЧЕГО не печатает (в обработчике нельзя звать
 *      printf): он только выставляет флаг.
 *   4) Проснувшись, основной цикл неблокирующими read() вычитывает всё,
 *      что готово, у всех клиентов сразу.
 *
 * Вариант задания:
 *   - клиент 1 (первый подключившийся): в конце выводится, СКОЛЬКО символов
 *     переведено в верхний регистр (только реально изменённые - строчные);
 *   - клиент 2 (второй подключившийся): в конце выводится ВРЕМЯ перевода
 *     (ЧЧ:ММ:СС.ммм);
 *   - остальные - как клиент 1.
 *
 * Каждая строка текста печатается с меткой "[ЧЧ:ММ:СС.ммм] [Client N]",
 * чтобы было видно, какой клиент её прислал, а итоговый отчёт по клиенту
 * тоже начинается с его номера.
 * ==========================================================================*/

#include <sys/types.h>    /* ssize_t, time_t                             */
#include <sys/socket.h>   /* socket, bind, listen, accept, AF_UNIX       */
#include <sys/un.h>       /* struct sockaddr_un                          */
#include <fcntl.h>        /* fcntl, F_SETOWN, F_SETFL, O_NONBLOCK        */
#include <stdio.h>        /* printf, perror, putchar                     */
#include <stdlib.h>       /* exit                                        */
#include <unistd.h>       /* read, close, unlink, usleep, getpid         */
#include <ctype.h>        /* toupper                                     */
#include <string.h>       /* memset, strncpy                             */
#include <errno.h>        /* errno, EAGAIN, EINTR                        */
#include <signal.h>       /* signal, sigaction, SIGIO, SIGINT, SIGTERM   */
#include <time.h>         /* clock_gettime, localtime, strftime          */
#ifdef __sun
#include <sys/ioctl.h>    /* ioctl                                       */
#include <stropts.h>      /* I_SETSIG, S_INPUT, S_RDNORM, S_HANGUP       */
#endif

#define SOCKET_PATH "my_socket"   /* путь к файлу сокета            */
#define MAX_CLIENTS 20            /* сколько клиентов обслуживаем   */
#define BUFFER_SIZE 1024          /* сколько читаем за один read    */

/* Состояние одного клиента */
struct client {
    int fd;                     /* дескриптор; -1 - слот свободен          */
    int id;                     /* номер: 1, 2, 3... по порядку подключения */
    unsigned long converted;    /* сколько символов реально сменили регистр */
    struct timespec conv_begin; /* когда начался перевод (первая замена)   */
    struct timespec conv_time;  /* время последнего перевода               */
    int has_conv_time;          /* 1 - была хотя бы одна замена регистра   */
    int at_line_start;          /* последний выведенный символ - '\n'?     */
};

static struct client clients[MAX_CLIENTS];

/* Номер для следующего подключившегося */
static int next_id = 1;

/* Флаг "пришёл SIGIO". Тип sig_atomic_t безопасен для записи в обработчике */
static volatile sig_atomic_t got_signal = 0;

/* ----------------------------------------------------------------------------
 * Обработчик SIGIO: только флаг. Печатать и делать malloc/printf здесь нельзя.
 * --------------------------------------------------------------------------*/
static void on_sigio(int sig) {
    (void)sig;
    got_signal = 1;
}

/* ----------------------------------------------------------------------------
 * Перевод сокета в асинхронный режим.
 * Возвращает:
 *    0 - всё включено (неблокирующий режим + SIGIO);
 *    1 - включён только неблокирующий режим (сигналы не поддерживаются,
 *        сервер продолжит работать опросом - данные не потеряются);
 *   -1 - не удалось перевести сокет в неблокирующий режим.
 * --------------------------------------------------------------------------*/
static int make_async(int fd) {
    int flags;

    flags = fcntl(fd, F_GETFL);
    if (flags == -1) {
        return -1;
    }

    /* O_NONBLOCK - read не должен зависать в основном цикле.
       На Linux ещё и O_ASYNC включает SIGIO (на illumos O_ASYNC нет -
       там работают через I_SETSIG ниже) */
    flags |= O_NONBLOCK;
#ifdef O_ASYNC
    flags |= O_ASYNC;
#endif
    if (fcntl(fd, F_SETFL, flags) == -1) {
        return -1;      /* без неблокирующего режима работать нельзя */
    }

    /* Кому посылать сигнал - этому процессу */
    if (fcntl(fd, F_SETOWN, getpid()) == -1) {
        return 1;
    }

#ifdef I_SETSIG
    /* illumos/Solaris: сокет - это STREAMS-устройство, события
       подписываются ioctl. S_INPUT/S_RDNORM - пришли данные,
       S_HANGUP - собеседник закрыл соединение */
    if (ioctl(fd, I_SETSIG, S_INPUT | S_RDNORM | S_HANGUP) == -1) {
        return 1;
    }
#endif

    return 0;
}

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

/* Только время, без скобок */
static void print_clock_at(const struct timespec *ts) {
    char time_buf[64];
    time_t sec = ts->tv_sec;
    strftime(time_buf, sizeof(time_buf), "%H:%M:%S", localtime(&sec));
    printf("%s.%03ld", time_buf, ts->tv_nsec / 1000000);
}

/* ----------------------------------------------------------------------------
 * Печать порции данных в верхнем регистре + подсчёт изменённых символов.
 * В начале каждой строки печатается метка времени и номер клиента
 * ([ЧЧ:ММ:СС.ммм] [Client N] ...) - чтобы в общем выводе было видно,
 * от какого клиента пришёл текст.
 * --------------------------------------------------------------------------*/
static void mark_conversion(struct client *cl);   /* определение ниже */

static void print_chunk(struct client *cl, const char *buf, ssize_t n) {
    for (ssize_t k = 0; k < n; k++) {
        char u = (char)toupper((unsigned char)buf[k]);

        /* Начало новой строки: метка времени + номер клиента */
        if (cl->at_line_start && u != '\n') {
            print_time();
            printf("[Client %d] ", cl->id);
            cl->at_line_start = 0;
        }

        if (u != buf[k]) {          /* была строчная буква - регистр сменился */
            mark_conversion(cl);
        }

        putchar(u);
        cl->at_line_start = (u == '\n');
    }
}

/* ----------------------------------------------------------------------------
 * Отметить перевод: запоминаем начало (первая замена) и конец (последняя).
 * По ним считается длительность перевода.
 * --------------------------------------------------------------------------*/
static void mark_conversion(struct client *cl) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    if (!cl->has_conv_time) {
        cl->conv_begin = now;
        cl->has_conv_time = 1;
    }
    cl->conv_time = now;
    cl->converted++;
}

/* Длительность перевода в микросекундах: от conv_begin до conv_time */
static long conv_duration_us(const struct client *cl) {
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
static void report(struct client *cl) {
    struct timespec now;

    if (!cl->at_line_start) {   /* отчёт - с новой строки */
        putchar('\n');
        cl->at_line_start = 1;
    }

    print_time();

    if (cl->id == 2) {
        const struct timespec *ts = &cl->conv_time;
        if (!cl->has_conv_time) {   /* переводить было нечего */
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
        printf("[Client %d] переведено в верхний регистр: %lu символов\n",
               cl->id, cl->converted);
    }

    fflush(stdout);   /* чтобы отчёт сразу был виден на экране */
}

/* ----------------------------------------------------------------------------
 * Обработчик SIGINT/SIGTERM: аккуратно свернуть работу.
 * Закрываем сокеты и удаляем файл сокета - иначе после Ctrl-C он останется
 * и следующий bind упадёт с EADDRINUSE.
 * --------------------------------------------------------------------------*/
static void cleanup(int sig) {
    (void)sig;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd != -1) {
            close(clients[i].fd);
        }
    }
    unlink(SOCKET_PATH);
    exit(0);
}

/* ----------------------------------------------------------------------------
 * Установка обработчиков сигналов.
 *
 * ВАЖНО: здесь используется sigaction, а НЕ signal.
 * На Solaris/illumos signal() ставит "одноразовый" обработчик: после первого
 * сигнала диспозиция сбрасывается на SIG_DFL, а у SIGPOLL (он же SIGIO)
 * действие по умолчанию - завершить процесс. Именно поэтому сервер умирал
 * с сообщением "Pollable Event" при первом же SIGIO. sigaction оставляет
 * обработчик установленным навсегда.
 * --------------------------------------------------------------------------*/
static void install_handlers(void) {
    struct sigaction sa;

    /* SIGIO (= SIGPOLL): "на сокете есть данные" */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigio;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;          /* системные вызовы не прерывать */
    if (sigaction(SIGIO, &sa, NULL) == -1) {
        perror("sigaction(SIGIO)");
    }

    /* SIGINT/SIGTERM: аккуратная уборка (закрыть сокеты, убрать файл) */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = cleanup;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* Запись в сокет, который клиент уже закрыл, не должна убивать процесс */
    signal(SIGPIPE, SIG_IGN);
}

int main(void) {
    int listen_fd, new_fd;
    struct sockaddr_un addr;
    int slot;
    char buf[BUFFER_SIZE];

    /* SIGINT/SIGTERM - уборка; SIGIO - "на сокете есть данные".
       Постоянные обработчики ставим через sigaction (см. install_handlers) */
    install_handlers();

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

    /* 2. Асинхронный режим для слушающего сокета: SIGIO придёт и при
       новом подключении */
    {
        int arc = make_async(listen_fd);
        if (arc < 0) {
            perror("make_async(listen)");
            exit(1);
        }
        if (arc > 0) {
            fprintf(stderr, "warning: SIGIO не включён, работаем опросом\n");
        }
    }

    printf("Task 32 server (async I/O + SIGIO) running...\n");
    fflush(stdout);

    /* 3. Все слоты свободны */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].id = 0;
        clients[i].converted = 0;
        clients[i].has_conv_time = 0;
        clients[i].at_line_start = 1;
    }

    /* 4. Основной цикл. Ждать "кто готов" не нужно: ядро само присылает
       SIGIO, и после этого мы вычитываем всё готовое */
    while (1) {
        got_signal = 0;

        /* Принимаем все новые соединения (accept неблокирующий: когда
           очередь пуста, он сразу возвращает -1 с EAGAIN) */
        while ((new_fd = accept(listen_fd, NULL, NULL)) != -1) {
            for (slot = 0; slot < MAX_CLIENTS; slot++)
                if (clients[slot].fd == -1) break;

            if (slot == MAX_CLIENTS) { close(new_fd); continue; }

            clients[slot].fd            = new_fd;
            clients[slot].id            = next_id++;
            clients[slot].converted     = 0;
            clients[slot].has_conv_time = 0;
            clients[slot].at_line_start = 1;

            /* И для клиентского сокета включаем асинхронный режим */
            if (make_async(new_fd) < 0) {
                perror("make_async(client)");
                close(new_fd);
                clients[slot].fd = -1;
            }
        }

        /* Читаем всё, что уже пришло. Каждый клиент читается до EAGAIN,
           поэтому ни один не задерживает остальных */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd == -1) continue;

            for (;;) {
                ssize_t n = read(clients[i].fd, buf, sizeof(buf));

                if (n > 0) {
                    print_chunk(&clients[i], buf, n);
                    continue;               /* может, есть ещё данные */
                }
                if (n == 0) {
                    /* Клиент закрыл соединение - отчёт и освобождение слота */
                    report(&clients[i]);
                    close(clients[i].fd);
                    clients[i].fd = -1;
                    break;
                }
                if (errno == EINTR) continue;   /* прервали сигналом - повтор */
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;  /* данных нет */
                /* настоящая ошибка чтения */
                perror("read");
                close(clients[i].fd);
                clients[i].fd = -1;
                break;
            }
        }

        /* Если сигнал не пришёл - короткий сон, чтобы не занимать процессор
           на 100 %. 1 мс: данные всё равно будут прочитаны сразу же */
        if (!got_signal) {
            usleep(1000);
        }
    }
    return 0;
}

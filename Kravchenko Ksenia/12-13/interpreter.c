/*
 * interpreter.c — основной цикл shell, запуск команд и перенаправление
 * стандартных потоков (задания 12 и 13).
 *
 * Логика работы:
 *   1. read_input_line() выводит приглашение и читает одну строку;
 *   2. parse_command_line() разбирает строку и заполняет command_table[];
 *   3. для каждой разобранной команды создаётся дочерний процесс (fork()),
 *      в котором при необходимости подключаются файлы перенаправления,
 *      после чего процесс заменяется программой пользователя (execvp());
 *   4. родительский процесс ждёт завершения потомка (waitpid()) либо,
 *      если указан символ '&', продолжает работу не дожидаясь его.
 */

#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <errno.h>

#include "interpreter.h"

/*
 * Глобальные переменные, которые заполняет парсер и читает основной цикл.
 * Каждый путь равен NULL, если соответствующего перенаправления в строке нет.
 */
char *input_file_path,   // Файл, подставляемый вместо стандартного ввода  ("< file").
    *output_file_path,   // Файл, перезаписываемый стандартным выводом     ("> file").
    *append_file_path;   // Файл, дополняемый стандартным выводом         (">> file").

struct shell_command command_table[MAX_COMMANDS_PER_LINE];

char run_in_background; // Ненулевое значение — команда запущена в фоне ("&").

/*
 * Подключает файл path к уже существующему дескриптору stream_fd.
 *
 * Параметры:
 *   path       — имя открываемого файла;
 *   open_flags — режим открытия (O_RDONLY, O_WRONLY | O_CREAT | O_TRUNC и т.п.);
 *   stream_fd  — номер стандартного дескриптора, который нужно подменить
 *                (STDIN_FILENO для ввода, STDOUT_FILENO для вывода).
 *
 * Функция работает только в дочернем процессе и при ошибке завершает его,
 * поэтому сбой перенаправления не затрагивает сам shell.
 */
static void attach_stream(const char *path, int open_flags, int stream_fd)
{
    int opened_fd;     // Дескриптор только что открытого файла.
    int duplicated_fd; // Копия дескриптора, полученная через dup().

    // Открываем файл; права 0666 дополнительно ограничиваются маской umask.
    opened_fd = open(path, open_flags, 0666);

    if (opened_fd == -1)
    {
        // Печатаем причину отказа (нет файла, нет прав и т.д.) и уходим из потомка.
        perror(path);
        _exit(1);
    }

    /*
     * Закрываем стандартный дескриптор, чтобы освободить его номер:
     * dup() всегда выдаёт наименьший свободный номер, а значит должен
     * вернуть именно stream_fd.
     */
    if (close(stream_fd) == -1)
    {
        perror("close");
        close(opened_fd);
        _exit(1);
    }

    duplicated_fd = dup(opened_fd);

    if (duplicated_fd == -1)
    {
        perror("dup");
        close(opened_fd);
        _exit(1);
    }

    /*
     * Страховка: если dup() вернул не тот номер, файл оказался подключён
     * не к стандартному потоку, и продолжать выполнение нельзя.
     */
    if (duplicated_fd != stream_fd)
    {
        fprintf(stderr, "dup: unexpected file descriptor\n");
        close(duplicated_fd);
        close(opened_fd);
        _exit(1);
    }

    // Исходный дескриптор больше не нужен: копия уже заняла нужный номер.
    close(opened_fd);
}

int main(int argc, char *argv[])
{
    int command_index;   // Номер обрабатываемой команды в command_table[].
    int command_count;   // Сколько команд вернул парсер для текущей строки.
    int child_status;    // Код завершения потомка, полученный через waitpid().

    pid_t child_pid;     // PID дочернего процесса.

    char input_line[1024]; // Буфер под одну строку ввода.
    char shell_prompt[50]; // Буфер под строку приглашения.

    (void)argc;

    // Приглашение вида "[имя_программы] " — имя берём из argv[0].
    snprintf(shell_prompt, sizeof(shell_prompt), "[%s] ", argv[0]);

    /*
     * Основной цикл: читаем строку, пока read_input_line() возвращает
     * положительное число прочитанных байт (0 — конец файла, <0 — ошибка).
     */
    while (read_input_line(shell_prompt, input_line, sizeof(input_line)) > 0)
    {
        // Разбор строки: результат — число готовых к запуску команд.
        command_count = parse_command_line(input_line);

        // Пустая строка или синтаксическая ошибка — возвращаемся к приглашению.
        if (command_count <= 0)
            continue;

        /*
         * Выполняем команды по порядку, каждую — в собственном дочернем
         * процессе. fork() создаёт почти полную копию текущего процесса.
         */
        for (command_index = 0; command_index < command_count; command_index++)
        {
            // На всякий случай пропускаем команду без аргументов.
            if (command_table[command_index].arguments[0] == NULL)
                continue;

            child_pid = fork();

            if (child_pid == -1)
            {
                // Ресурсы системы исчерпаны: сообщаем и переходим к следующей команде.
                perror("fork");
                continue;
            }

            // В потомке fork() возвращает 0 — здесь начинается новый процесс.
            if (child_pid == 0)
            {
                /*
                 * Перенаправление ввода допустимо только для первой команды
                 * строки: читать из файла будет именно она.
                 */
                if (command_index == 0 && input_file_path != NULL)
                {
                    attach_stream(
                        input_file_path,
                        O_RDONLY,
                        STDIN_FILENO);
                }

                /*
                 * Перенаправление вывода задаётся только для последней команды
                 * строки: именно она формирует итоговый результат.
                 */
                if (command_index == command_count - 1)
                {
                    if (output_file_path != NULL)
                    {
                        // ">" — файл создаётся или полностью перезаписывается.
                        attach_stream(
                            output_file_path,
                            O_WRONLY | O_CREAT | O_TRUNC,
                            STDOUT_FILENO);
                    }
                    else if (append_file_path != NULL)
                    {
                        // ">>" — данные добавляются в конец существующего файла.
                        attach_stream(
                            append_file_path,
                            O_WRONLY | O_CREAT | O_APPEND,
                            STDOUT_FILENO);
                    }
                }

                /*
                 * Заменяем образ потомка программой пользователя:
                 * arguments[0] — имя программы (ищется по PATH),
                 * arguments  — массив её аргументов, завершённый NULL.
                 */
                execvp(
                    command_table[command_index].arguments[0],
                    command_table[command_index].arguments);

                /*
                 * Успешный execvp() не возвращается. Если управление всё же
                 * вернулось, запустить программу не удалось — печатаем причину
                 * и завершаем потомка с кодом 127 (как это делает обычный shell).
                 */
                perror(command_table[command_index].arguments[0]);
                _exit(127);
            }

            // Дальше работает только родительский процесс.

            if (run_in_background)
            {
                /*
                 * Фоновый режим: не ждём потомка, а лишь сообщаем его PID
                 * и сразу возвращаемся к работе с остальными командами строки.
                 */
                printf("background process PID: %ld\n", (long)child_pid);
                fflush(stdout);
            }
            else
            {
                /*
                 * Обычный режим: дожидаемся завершения конкретного потомка.
                 * Если ожидание прервано сигналом (EINTR), повторяем вызов,
                 * как того требует документация на waitpid().
                 */
                while (waitpid(child_pid, &child_status, 0) == -1)
                {
                    if (errno == EINTR)
                        continue;

                    perror("waitpid");
                    break;
                }
            }
        }
    }

    return 0;
}

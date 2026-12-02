/*
 * command_parser.c — разбор строки ввода на список простых команд.
 *
 * Парсер проходит строку слева направо и заполняет глобальную таблицу
 * command_table[]. Аргументы команд отделяются друг от друга пробелами
 * и табуляцией, а специальные символы задают:
 *   ';'  — границу между командами;
 *   '|'  — конвейер: вывод одной команды становится вводом следующей;
 *   '<'  — файл, из которого читает первая команда;
 *   '>'  — файл, в который пишет последняя команда (с перезаписью);
 *   '>>' — файл, в который последняя команда дописывает данные;
 *   '&'  — запуск команды в фоновом режиме.
 *
 * Строка модифицируется на месте: на месте разделителей расставляются
 * нулевые байты, поэтому аргументы становятся обычными C-строками.
 */

#include <stdio.h>
#include <ctype.h>
#include <string.h>

#include "interpreter.h"

static char *skip_whitespace(register char *);

/*
 * Находит конец текущего слова.
 *
 * Параметры:
 *   word       — начало слова во входной строке;
 *   delimiters — строка символов, любой из которых считается разделителем.
 *
 * Возвращает указатель на символ, с которого нужно продолжить разбор.
 * Если слово упёрлось в пробельный символ, он заменяется на '\0'
 * (слово обрезается), а возвращается адрес следующего за ним символа.
 * Если слово упёрлось в специальный символ ('|', ';', '<', '>' и т.п.),
 * он остаётся нетронутым: его обработает основной цикл разбора.
 * Если разделителей в строке больше нет, возвращается конец строки.
 */
static char *find_word_end(char *word, const char *delimiters)
{
    char *end = strpbrk(word, delimiters);

    if (end == NULL)
        return word + strlen(word);

    if (isspace((unsigned char)*end))
    {
        *end = '\0';
        return end + 1;
    }

    return end;
}

/*
 * Разбирает одну строку ввода и заполняет command_table[].
 *
 * Возвращает количество команд, которые нужно выполнить:
 *   0  — в строке не было ни одной команды (например, пустая строка);
 *  -1  — синтаксическая ошибка, выполнять строку нельзя.
 *
 * Побочные эффекты: заполняет command_table[], а также глобальные
 * input_file_path / output_file_path / append_file_path / run_in_background.
 */
int parse_command_line(char *line_text)
{
    int argument_index,        // Индекс очередного аргумента текущей команды.
        command_index;         // Индекс текущей команды в command_table[].
    register char *cursor;     // Текущая позиция во входной строке.
    char append_flag = 0;      // 1 — встречено ">>", 0 — одиночное ">".
    int command_count_result;  // Значение, которое вернёт функция.
    register int reset_index;  // Счётчик при очистке таблицы команд.
    static char delimiters[] = " \t|&<>;\n"; // Разделители слов и метасимволы.

    // Сбрасываем состояние, оставшееся от разбора предыдущей строки.
    run_in_background = argument_index = command_index = command_count_result = 0;
    cursor = line_text;
    input_file_path = output_file_path = append_file_path = (char *)NULL;

    // Полностью очищаем таблицу команд: важно убрать старые аргументы и флаги.
    for (reset_index = 0; reset_index < MAX_COMMANDS_PER_LINE; reset_index++)
    {
        command_table[reset_index].connection_flags = 0;
        command_table[reset_index].arguments[0] = NULL;
    }

    // Основной проход по строке, пока не встретился её конец.
    while (*cursor)
    {
        cursor = skip_whitespace(cursor);
        if (!*cursor)
            break;

        // Распознаём специальный символ shell; обычный текст — это аргумент.
        switch (*cursor)
        {
        case '&':
            // Символ '&' в любом месте строки включает фоновый режим.
            ++run_in_background;
            *cursor++ = '\0';
            break;

        case '>':
            // По умолчанию это перезапись, а ">>" — дописывание в файл.
            append_flag = 0;
            if (*(cursor + 1) == '>')
            {
                ++append_flag;
                *cursor++ = '\0';
            }
            *cursor++ = '\0';
            cursor = skip_whitespace(cursor);

            // После знака перенаправления обязано стоять имя файла.
            if (!*cursor)
            {
                fprintf(stderr, "syntax error\n");
                return (-1);
            }

            // Запоминаем путь: append_file_path — для ">>", output_file_path — для ">".
            if (append_flag)
                append_file_path = cursor;
            else
                output_file_path = cursor;

            append_flag = 0;
            cursor = find_word_end(cursor, delimiters);
            break;

        case '<':
            *cursor++ = '\0';
            cursor = skip_whitespace(cursor);

            // После знака '<' тоже требуется имя файла.
            if (!*cursor)
            {
                fprintf(stderr, "syntax error\n");
                return (-1);
            }

            input_file_path = cursor;
            cursor = find_word_end(cursor, delimiters);
            break;

        case '|':
            // Конвейер не может начинаться с пустой команды.
            if (argument_index == 0)
            {
                fprintf(stderr, "syntax error\n");
                return (-1);
            }

            // Текущая команда отдаёт вывод дальше, следующая — принимает ввод.
            command_table[command_index++].connection_flags |= FLAG_OUTPUT_PIPE;
            command_table[command_index].connection_flags |= FLAG_INPUT_PIPE;
            *cursor++ = '\0';
            argument_index = 0;
            break;

        case ';':
            // ';' просто завершает текущую команду и начинает новую.
            *cursor++ = '\0';
            ++command_index;
            argument_index = 0;
            break;

        default:
            /*
             * Обычное слово — это аргумент текущей команды.
             * Первый аргумент команды одновременно означает, что в строке
             * появилась ещё одна выполняемая команда, поэтому запоминаем
             * результат как "номер команды + 1".
             */
            if (argument_index == 0)
                command_count_result = command_index + 1;

            command_table[command_index].arguments[argument_index++] = cursor;
            command_table[command_index].arguments[argument_index] = (char *)NULL;
            cursor = find_word_end(cursor, delimiters);
            break;
        }
    }

    // Строка не должна заканчиваться знаком конвейера без правой команды.
    if (command_index > 0 && (command_table[command_index - 1].connection_flags & FLAG_OUTPUT_PIPE))
    {
        if (argument_index == 0)
        {
            fprintf(stderr, "syntax error\n");
            return (-1);
        }
    }

    return (command_count_result);
}

/*
 * Пропускает пробельные символы (пробел, табуляцию и т.п.).
 * Возвращает указатель на первый непробельный символ строки.
 */
static char *skip_whitespace(register char *cursor)
{
    while (*cursor && isspace((unsigned char)*cursor))
        ++cursor;

    return cursor;
}

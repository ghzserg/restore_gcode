// (C) 2025 ghzserg https://github.com/ghzserg/zmod/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "cJSON.h"

#define BUFFER_SIZE 10240
#define MAX_CMD_LEN BUFFER_SIZE+128

int en=1;


long find_previous_newline(FILE *f, long end_pos) {
    long pos = end_pos;
    while (pos >= 0) {
        if (fseek(f, pos, SEEK_SET) != 0) {
            return -1;
        }
        int c = fgetc(f);
        if (c == '\n') {
            return pos;
        } else if (c == EOF) {
            return -1;
        }
        pos--;
    }
    return -1;
}

char *find_exclude_start(FILE *f, long end_pos) {
    long start_pos = -1;
    long current_pos = 0;
    char line_buffer[BUFFER_SIZE];
    char *result_line = NULL;
//    char cmd[MAX_CMD_LEN];

//    SEND_CMD("EXCLUDE_OBJECT_DEFINE RESET=1");
    // Перемещаемся в начало файла
    rewind(f);

    while (fgets(line_buffer, sizeof(line_buffer), f)) {
        current_pos = ftell(f) - strlen(line_buffer); // Начало текущей строки

        // Прекращаем поиск, если вышли за границу end_pos
        if (current_pos > end_pos) break;

        // Проверяем строку на наличие меток
        int has_stop = (strstr(line_buffer, "EXCLUDE_OBJECT_STOP") != NULL);
        int has_start = (strstr(line_buffer, "EXCLUDE_OBJECT_START") != NULL);
//        int has_define = (strstr(line_buffer, "EXCLUDE_OBJECT_DEFINE") != NULL);

//        if (has_define) {
////            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"%s\"", line_buffer);
////            SEND_CMD(cmd);
//            SEND_CMD(line_buffer);
//        }

        if (has_stop) {
            start_pos = -1;
        } else if (has_start) {
            start_pos = current_pos;
        }
    }

    // Возвращаем результат, если нашли стартовую позицию
    if (start_pos != -1) {
        fseek(f, start_pos, SEEK_SET);
        result_line = malloc(BUFFER_SIZE);
        if (fgets(result_line, BUFFER_SIZE, f)) {
            // Обрезаем символ перевода строки
            char *newline = strchr(result_line, '\n');
            if (newline) *newline = '\0';
        } else {
            free(result_line);
            result_line = NULL;
        }
    }

    return result_line;
}

int send_command(int sockfd, const char *command) {
    cJSON *request = cJSON_CreateObject();
    if (!request) return -1;
    cJSON *params = cJSON_AddObjectToObject(request, "params");
    if (!params || !cJSON_AddNumberToObject(request, "id", 1)
        || !cJSON_AddStringToObject(request, "method", "gcode/script")
        || !cJSON_AddStringToObject(params, "script", command)) {
        cJSON_Delete(request);
        return -1;
    }
    char *data = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);
    if (!data) return -1;

    // Передаём весь JSON вместе с разделителем.
    size_t len = strlen(data);
    data[len++] = '\x03';
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(sockfd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(data);
            return -1;
        }
        sent += n;
    }
    free(data);

    // Ответ Klipper может прийти несколькими частями.
    char buffer[BUFFER_SIZE];
    size_t used = 0;
    while (used < sizeof(buffer) - 1) {
        ssize_t n = read(sockfd, buffer + used, sizeof(buffer) - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        char *end = memchr(buffer + used, '\x03', n);
        used += n;
        if (!end) continue;
        *end = '\0';
        cJSON *response = cJSON_Parse(buffer);
        cJSON *id = cJSON_GetObjectItem(response, "id");
        int ok = cJSON_IsNumber(id) && id->valueint == 1
            && !cJSON_GetObjectItem(response, "error")
            && cJSON_IsObject(cJSON_GetObjectItem(response, "result"));
        if (!ok) fprintf(stderr, "%s\n", buffer);
        cJSON_Delete(response);
        return ok ? 0 : -1;
    }
    return -1;
}

char* read_file(const char *filename) {
    FILE *f = fopen(filename, "rt");
    if (!f) return NULL;

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);

    char *data = malloc(len + 1);
    fread(data, 1, len, f);
    data[len] = '\0';
    fclose(f);
    return data;
}

int validate_json_structure(cJSON *root) {

    const char *required_fields[] = {
        "position", "absolute_coords", "e_mode", "gcode_offset",
        "pressure_advance", "retract_params", "file_params", "bed_target",
        "extruder_target", "extruder1_target", "extruder2_target", "extruder3_target",
        "fan_speed", "chamber_fan_speed", "chamber_cool_fan_speed",
        "extrude_factor", "speed_factor",
        "bed_mesh_profile", "excluded_objects",  NULL
    };

    for (int i = 0; required_fields[i]; i++) {
        if (!cJSON_GetObjectItemCaseSensitive(root, required_fields[i])) {
            fprintf(stderr, "Отсуствует обязательное поле: %s\n", required_fields[i]);
            return 0;
        }
    }

    cJSON *item;
    if (!cJSON_IsArray((item = cJSON_GetObjectItem(root, "position"))) || cJSON_GetArraySize(item) != 4) {
        fprintf(stderr, "Invalid position format\n");
        return 0;
    }

    if (!cJSON_IsBool((item = cJSON_GetObjectItem(root, "absolute_coords")))) {
        fprintf(stderr, "Invalid absolute_coords format\n");
        return 0;
    }

    if (!cJSON_IsString((item = cJSON_GetObjectItem(root, "e_mode")))) {
        fprintf(stderr, "Invalid e_mode format\n");
        return 0;
    }

    return 1;
}

int generate_gcode(cJSON *root, int sockfd, const char *prefix) {
    char *script = NULL;
    size_t script_len = 0;
    FILE *stream = open_memstream(&script, &script_len);
    if (!stream) return -1;
#define SEND_CMD(cmd) do { if (fprintf(stream, "%s\n", cmd) < 0) goto fail; } while(0)
    char cmd[MAX_CMD_LEN];

    cJSON *position = cJSON_GetObjectItem(root, "position");
    cJSON *z_pos = cJSON_GetArrayItem(position, 2);

    cJSON *offset = cJSON_GetObjectItem(root, "gcode_offset");
    double z = cJSON_GetObjectItem(offset, "z_offset")->valuedouble;

    // Устанавливаем расчетное место
    cJSON *pause_z = cJSON_GetObjectItem(root, "pause_z");
    double old_z = cJSON_IsNumber(pause_z) ? pause_z->valuedouble : z_pos->valuedouble + z;
    snprintf(cmd, sizeof(cmd), "SET_KINEMATIC_POSITION Z=%.3f", old_z);
    SEND_CMD(cmd);
    snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"SET_KINEMATIC_POSITION Z=%.3f\"", old_z);
    SEND_CMD(cmd);

    // Прогреваем сопло, поднимаемся на 5 мм, g28 X Y, возвращаем на место активный экструдер
    cJSON *tool = cJSON_GetObjectItem(root, "print_extruder");
    if (cJSON_IsNumber(tool) && tool->valueint >= 0 && tool->valueint < 4) {
        snprintf(cmd, sizeof(cmd), "_PREPARE_RESTORE_TEMP T=%d", tool->valueint);
        SEND_CMD(cmd);
    } else {
        SEND_CMD("_PREPARE_RESTORE_TEMP");
    }

    cJSON *e = cJSON_GetArrayItem(position, 3);
    if (e && e->valuedouble != 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Restoring extruder status. G92 E%.3f\"", e->valuedouble);
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Восстанавливаю статус экструдера. G92 E%.3f\"", e->valuedouble);
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "G92 E%.3f", e->valuedouble);
        SEND_CMD(cmd);
    }

    const char *e_mode = cJSON_GetObjectItem(root, "e_mode")->valuestring;
    if (en == 1) {
        if (strcmp(e_mode, "absolute"))
            SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Setting absolute extruder mode. M82\"");
        else
            SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Setting relative extruder mode. M83\"");
    } else {
        if (strcmp(e_mode, "absolute"))
            SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Устанавливаю абсолютный режим работы экструдера. M82\"");
        else
            SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Устанавливаю относительный режим работы экструдера. M83\"");
    }
    SEND_CMD(strcmp(e_mode, "absolute") ? "M83" : "M82");

    double x = cJSON_GetObjectItem(offset, "x_offset")->valuedouble;
    double y = cJSON_GetObjectItem(offset, "y_offset")->valuedouble;
    {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Setting offset. X=%.3f Y=%.3f Z=%.3f\"", x, y, z);
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Устанавливаю офсет. X=%.3f Y=%.3f Z=%.3f\"", x, y, z);
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "_SET_GCODE_OFFSET_FAST X=%.3f Y=%.3f Z=%.3f FROM=RESTORE", x, y, z);
        SEND_CMD(cmd);
    }

    const char *mesh = cJSON_GetObjectItem(root, "bed_mesh_profile")->valuestring;
    if (strlen(mesh) > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Loading bed profile %s\"", mesh);
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Загружаю профиль стола %s\"", mesh);
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "_ZRESTORE_MESH_LOAD MESH=%s", mesh);
        SEND_CMD(cmd);
    }

    cJSON *pa = cJSON_GetObjectItem(root, "pressure_advance");
    double adv = cJSON_GetObjectItem(pa, "value")->valuedouble;
    double smooth = cJSON_GetObjectItem(pa, "smooth_time")->valuedouble;
    if (adv > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Setting pressure advance %.3f, PA smoothing time %.3f\"", adv, smooth);
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Устанавливаю параметры pressure advance %.3f, время сглаживания PA %.3f\"", adv, smooth);
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "SET_PRESSURE_ADVANCE ADVANCE=%.3f ADVANCE_SMOOTHING=%.3f", adv, smooth);
        SEND_CMD(cmd);
    }

    cJSON *retract = cJSON_GetObjectItem(root, "retract_params");
    double r_len = cJSON_GetObjectItem(retract, "retract_length")->valuedouble;
    double r_speed = cJSON_GetObjectItem(retract, "retract_speed")->valuedouble;
    double ur_len = cJSON_GetObjectItem(retract, "unretract_length")->valuedouble;
    double ur_speed = cJSON_GetObjectItem(retract, "unretract_speed")->valuedouble;
    if (r_len > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Setting retract parameters (length %.3f, speed %.3f, extra length %.3f, feed speed %.3f)\"",
                r_len, r_speed, ur_len, ur_speed);
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Устанавливаю параметры ретракта (длина %.3f, скорость %.3f, доп. длина подачи %.3f, скорость подачи %.3f)\"",
                r_len, r_speed, ur_len, ur_speed);
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "SET_RETRACTION RETRACT_LENGTH=%.3f RETRACT_SPEED=%.3f UNRETRACT_EXTRA_LENGTH=%.3f UNRETRACT_SPEED=%.3f",
                r_len, r_speed, ur_len, ur_speed);
        SEND_CMD(cmd);
    }

    double bed_target = cJSON_GetObjectItem(root, "bed_target")->valuedouble;
    if (bed_target > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Heating bed to %.1f degrees\"", bed_target);
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Грею стол до %.1f градусов\"", bed_target);
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "M190 S%.1f", bed_target);
        SEND_CMD(cmd);
    }

    double t0 = cJSON_GetObjectItem(root, "extruder_target")->valuedouble;
    double t1 = cJSON_GetObjectItem(root, "extruder1_target")->valuedouble;
    double t2 = cJSON_GetObjectItem(root, "extruder2_target")->valuedouble;
    double t3 = cJSON_GetObjectItem(root, "extruder3_target")->valuedouble;

    if (t0 > 0 || t1 > 0 || t2 > 0 || t3 > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Heating active extruders -> T0: %.1f, T1: %.1f, T2: %.1f, T3: %.1f\"", t0, t1, t2, t3);
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Прогрев активных экструдеров -> T0: %.1f, T1: %.1f, T2: %.1f, T3: %.1f\"", t0, t1, t2, t3);
        SEND_CMD(cmd);

        // Запускаем параллельный нагрев всех ТЭН-ов одновременно через M104
        if (t0 > 0) { snprintf(cmd, sizeof(cmd), "M104 S%.1f T0", t0); SEND_CMD(cmd); }
        if (t1 > 0) { snprintf(cmd, sizeof(cmd), "M104 S%.1f T1", t1); SEND_CMD(cmd); }
        if (t2 > 0) { snprintf(cmd, sizeof(cmd), "M104 S%.1f T2", t2); SEND_CMD(cmd); }
        if (t3 > 0) { snprintf(cmd, sizeof(cmd), "M104 S%.1f T3", t3); SEND_CMD(cmd); }

        // Ожидаем стабилизации температур (M109)
        if (t0 > 0) { snprintf(cmd, sizeof(cmd), "_WAIT_TEMP T=0 EXTRUDER_TEMP=%.1f BED_TEMP=0 FROM=restore_gcode", t0); SEND_CMD(cmd); }
        if (t1 > 0) { snprintf(cmd, sizeof(cmd), "_WAIT_TEMP T=1 EXTRUDER_TEMP=%.1f BED_TEMP=0 FROM=restore_gcode", t1); SEND_CMD(cmd); }
        if (t2 > 0) { snprintf(cmd, sizeof(cmd), "_WAIT_TEMP T=2 EXTRUDER_TEMP=%.1f BED_TEMP=0 FROM=restore_gcode", t2); SEND_CMD(cmd); }
        if (t3 > 0) { snprintf(cmd, sizeof(cmd), "_WAIT_TEMP T=3 EXTRUDER_TEMP=%.1f BED_TEMP=0 FROM=restore_gcode", t3); SEND_CMD(cmd); }
    }

    SEND_CMD("LOAD_CELL_TARE");

    double fan_speed = cJSON_GetObjectItem(root, "fan_speed")->valuedouble;
    if (fan_speed > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Setting fan speed to %d\"", (int)(fan_speed * 255));
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Включаю кулер до %d\"", (int)(fan_speed * 255));
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "M106 S%d", (int)(fan_speed * 255));
        SEND_CMD(cmd);
    }

    double chamber_cool_fan_speed = cJSON_GetObjectItem(root, "chamber_cool_fan_speed")->valuedouble;
    if (chamber_cool_fan_speed > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Setting chamber_cool fan speed to %d\"", (int)(chamber_cool_fan_speed * 255));
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Включаю кулер chamber_cool до %d\"", (int)(chamber_cool_fan_speed * 255));
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "SET_FAN_SPEED FAN=chamber_cool_fan SPEED=%.2f", chamber_cool_fan_speed);
        SEND_CMD(cmd);
    }

    double chamber_fan_speed = cJSON_GetObjectItem(root, "chamber_fan_speed")->valuedouble;
    if (chamber_fan_speed > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Setting chamber_cool fan speed to %d\"", (int)(chamber_fan_speed * 255));
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Включаю кулер chamber до %d\"", (int)(chamber_fan_speed * 255));
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "SET_FAN_SPEED FAN=chamber_fan SPEED=%.2f", chamber_fan_speed);
        SEND_CMD(cmd);
    }

    double extrude_factor = cJSON_GetObjectItem(root, "extrude_factor")->valuedouble;
    if (extrude_factor > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Setting flow rate to %d\"", (int)(extrude_factor * 100));
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Устанавливаю поток %d\"", (int)(extrude_factor * 100));
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "M221 S%d", (int)(extrude_factor * 100));
        SEND_CMD(cmd);
    }

    double speed_factor = cJSON_GetObjectItem(root, "speed_factor")->valuedouble;
    if (speed_factor > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Setting speed to %d\"", (int)(speed_factor * 100));
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Устанавливаю скорость %d\"", (int)(speed_factor * 100));
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "_SPEED_SET SPEED=%d", (int)(speed_factor * 100));
        SEND_CMD(cmd);
    }

    cJSON *file_params = cJSON_GetObjectItem(root, "file_params");
    const char *fpath = cJSON_GetObjectItem(file_params, "file_path")->valuestring;

    if (strstr(fpath, prefix) == fpath) fpath += strlen(prefix);

    if (strlen(fpath) > 0) {
        if (en == 1)
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Loading file '%s'\"", fpath);
        else
            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Загружаю файл '%s'\"", fpath);
        SEND_CMD(cmd);
        snprintf(cmd, sizeof(cmd), "M23 %s", fpath);
        SEND_CMD(cmd);

        if (en == 1)
            SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Loading exclude objects\"");
        else
            SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Загружаю исключение объектов\"");

        SEND_CMD("EXCLUDE_OBJECT_DEFINE RESET=1");
        snprintf(cmd, sizeof(cmd), "ZEXCLUDE FILENAME=\"%s\"", fpath);
        SEND_CMD(cmd);

        long fpos = (long)cJSON_GetObjectItem(file_params, "file_position")->valuedouble;
        if (fpos > 0) {
            if (en == 1)
                snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Saved file position %ld\"", fpos);
            else
                snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Сохраненная позиция в файле %ld\"", fpos);
            SEND_CMD(cmd);

            FILE *f = fopen(cJSON_GetObjectItem(file_params, "file_path")->valuestring, "rb");
            if (!f) {
                if (en == 1)
                    snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Cannot open file\"");
                else
                    snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Не могу открыть файл\"");
                fprintf(stderr, "%s\n", cmd);
                goto fail;
            }

            if (en == 1)
                SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Loading object list\"");
            else
                SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Загружаю список объектов\"");
            char *exclude_line = find_exclude_start(f, fpos);
            if (exclude_line != NULL) {
                if (en == 1)
                    snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Marking object start\"");
                else
                    snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Помечаю старт объекта\"");
                SEND_CMD(cmd);
                int written = fprintf(stream, "%s\n", exclude_line);
                free(exclude_line);
                if (written < 0) goto fail;
            }

            // Получаем массив excluded_objects
            cJSON *excluded_objects = cJSON_GetObjectItemCaseSensitive(root, "excluded_objects");
            if (cJSON_IsArray(excluded_objects)) {
                // Перебор элементов массива
                cJSON *current;
                cJSON_ArrayForEach(current, excluded_objects) {
                    if (cJSON_IsString(current)) {
                        if (en==1)
                            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Excluding object %s\"", current->valuestring);
                        else
                            snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Помечаю исключенным объект %s\"", current->valuestring);
                        SEND_CMD(cmd);
                        snprintf(cmd, sizeof(cmd), "EXCLUDE_OBJECT NAME=%s", current->valuestring);
                        SEND_CMD(cmd);
                    }
                }
            }

            fpos = find_previous_newline(f, fpos);
            fclose(f);

            if (en==1)
                snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Moving to calculated file position %ld\"", fpos);
            else
                snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Перехожу к рассчитанной позиции в файле %ld\"", fpos);
            SEND_CMD(cmd);
            snprintf(cmd, sizeof(cmd), "M26 S%ld", fpos);
            SEND_CMD(cmd);
        }

        SEND_CMD("_TEST_MIN_MAX");
        SEND_CMD("_PREPARE_RESTORE");

        cJSON *x_pos = cJSON_GetArrayItem(position, 0);
        cJSON *y_pos = cJSON_GetArrayItem(position, 1);

        if (x_pos->valuedouble != 0 || y_pos->valuedouble != 0 || z_pos->valuedouble != 0) {
            if (en==1)
                snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Returning nozzle to last position X%.3f Y%.3f Z%.3f F6000\"",
                    x_pos->valuedouble, y_pos->valuedouble, z_pos->valuedouble);
            else
                snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Возвращаю сопло на последнюю позицию X%.3f Y%.3f Z%.3f F6000\"",
                    x_pos->valuedouble, y_pos->valuedouble, z_pos->valuedouble);
            SEND_CMD(cmd);
            SEND_CMD("G90");
            snprintf(cmd, sizeof(cmd), "G1 X%.3f F6000", x_pos->valuedouble);
            SEND_CMD(cmd);
            SEND_CMD("M400");
            snprintf(cmd, sizeof(cmd), "G1 Y%.3f F6000", y_pos->valuedouble);
            SEND_CMD(cmd);
            SEND_CMD("M400");
            snprintf(cmd, sizeof(cmd), "G1 Z%.3f F6000", z_pos->valuedouble);
            SEND_CMD(cmd);
            SEND_CMD("M400");
        }

        if (en==1)
            SEND_CMD(cJSON_GetObjectItem(root, "absolute_coords")->valueint ? "RESPOND PREFIX=\"//\" MSG=\"Setting absolute positioning mode\"" : "RESPOND PREFIX=\"//\" MSG=\"Setting relative positioning mode\"");
        else
            SEND_CMD(cJSON_GetObjectItem(root, "absolute_coords")->valueint ? "RESPOND PREFIX=\"//\" MSG=\"Устанавливаю абсолютный режим смещения\"" : "RESPOND PREFIX=\"//\" MSG=\"Устанавливаю относительный режим смещения\"");
        SEND_CMD(cJSON_GetObjectItem(root, "absolute_coords")->valueint ? "G90" : "G91");

        SEND_CMD("ZCONTROL_ABORT");
        SEND_CMD("ZCONTROL_ON");

        // Ищем и выполняем SET_PRINT_STATS_INFO
        FILE *print_file = fopen(fpath, "r");
        if (!print_file) {
            char full_path[BUFFER_SIZE];
            snprintf(full_path, sizeof(full_path), "%s/%s", prefix, fpath);
            print_file = fopen(full_path, "r");
        }

        if (print_file) {
            char line[BUFFER_SIZE];
            while (fgets(line, sizeof(line), print_file)) {
                // Проверяем, начинается ли строка с "SET_PRINT_STATS_INFO"
                if (strncmp(line, "SET_PRINT_STATS_INFO", 20) == 0) {
                    // Удаляем символ новой строки, если он есть
                    char *newline = strchr(line, '\n');
                    if (newline) *newline = '\0';

                    // Отправляем команду через Klipper
                    if (en == 1)
                        snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Executing SET_PRINT_STATS_INFO command\"");
                    else
                        snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Выполняю команду SET_PRINT_STATS_INFO\"");
                    SEND_CMD(cmd);
                    SEND_CMD(line);
                    break;
                }
            }
            fclose(print_file);
        } else {
            if (en == 1)
                snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Could not open print file to find SET_PRINT_STATS_INFO\"");
            else
                snprintf(cmd, sizeof(cmd), "RESPOND PREFIX=\"//\" MSG=\"Не удалось открыть файл печати для поиска SET_PRINT_STATS_INFO\"");
            SEND_CMD(cmd);
        }

        if (en==1)
            SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Starting print\"");
        else
            SEND_CMD("RESPOND PREFIX=\"//\" MSG=\"Запускаю печать\"");
        SEND_CMD("M24");

        SEND_CMD("_AFTER_RESTORE");
    }
#undef SEND_CMD
    if (fclose(stream) != 0) {
        free(script);
        return -1;
    }
    int result = send_command(sockfd, script);
    free(script);
    return result;

fail:
    fclose(stream);
    free(script);
    return -1;
}

int main(int argc, char *argv[]) {
    const char *filename = (argc > 1) ? argv[1] : "/opt/config/mod_data/klipper_data.json";
    const char *socker_name = (argc > 2) ? argv[2] : "/tmp/uds";
    const char *dir_name = (argc > 3) ? argv[3] : "/data";
    const char *lang = (argc > 4) ? argv[4] : "en";
    if (strncmp(lang, "ru", 2) == 0) {
        en = 0;
    }

    char *json_data = read_file(filename);
    if (!json_data) {
        if (en==1)
            fprintf(stderr, "Error reading file %s\n", filename);
        else
            fprintf(stderr, "Ошибка чтения файла %s\n", filename);
        return 1;
    }

    cJSON *json = cJSON_Parse(json_data);
    free(json_data);
    if (!json || !validate_json_structure(json)) {
        if (en==1)
            fprintf(stderr, "JSON error\n");
        else
            fprintf(stderr, "Ошибка json\n");
        cJSON_Delete(json);
        return 1;
    }

    int sockfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sockfd == -1) {
        if (en==1)
            perror("Can not make socket");
        else
            perror("Не могу создать сокет");
        cJSON_Delete(json);
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socker_name, sizeof(addr.sun_path) - 1);

    if (connect(sockfd, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        if (en==1)
            perror("Failed to connect to Klipper");
        else
            perror("Соединение с клиппер неуспешно");
        close(sockfd);
        cJSON_Delete(json);
        return 1;
    }

    daemon(0, 0);
    int result = generate_gcode(json, sockfd, dir_name);
    close(sockfd);
    cJSON_Delete(json);

    if (result != 0) {
        if (en==1)
            fprintf(stderr, "Errors sending data to Klipper\n");
        else
            fprintf(stderr, "Ошибки при отправке данных в клиппер\n");
        return 1;
    }

    if (en==1)
        printf("Recovery data sent successfully\n");
    else
        printf("Данные восстановления успешно отправлены\n");
    return 0;
}

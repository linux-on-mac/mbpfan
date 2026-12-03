/**
 *  mbpfan.c - automatically control fan for MacBook Pro
 *  Copyright (C) 2010  Allan McRae <allan@archlinux.org>
 *  Modifications by Rafael Vega <rvega@elsoftwarehamuerto.org>
 *  Modifications (2012) by Ismail Khatib <ikhatib@gmail.com>
 *  Modifications (2012-present) by Daniel Graziotin <daniel@ineed.coffee> [CURRENT MAINTAINER]
 *  Modifications (2017-present) by Robert Musial <rmusial@fastmail.com>
 *  Modifications (2018-present) by Ati Sharma <ati.sharma@gmail.com>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *
 *  Notes:
 *    Assumes any number of processors, cores, sensors and fans
 *    (as defined in NUM_PROCESSORS, NUM_HWMONS, NUM_TEMP_INPUTS and NUM_FANS)
 *    It uses only the temperatures from the processors as input.
 *    Requires coretemp and applesmc kernel modules to be loaded.
 *    Requires root use
 *
 *  Tested models: see README.md
 */

#include <linux/limits.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <unistd.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <syslog.h>
#include <stdbool.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/syslog.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/errno.h>
#include "daemon.h"
#include "mbpfan.h"
#include "global.h"
#include "settings.h"
#include "util.h"

/* lazy min/max... */
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))

#define CORETEMP_PATH "/sys/devices/platform/coretemp.0"
#define APPLESMC_PATH "/sys/devices/platform/applesmc.768"
#define ALT_APPLESMC_PATH "/sys/bus/acpi/drivers/applesmc"

/* temperature thresholds
 * low_temp - temperature below which fan speed will be at minimum
 * high_temp - fan will increase speed when higher than this temperature
 * max_temp - fan will run at full speed above this temperature */
int low_temp = 63;  // try ranges 55-63
int high_temp = 66; // try ranges 58-66
int max_temp = 86;  // do not set it > 90

// maximum number of processors etc supported
#define NUM_PROCESSORS 6
#define NUM_HWMONS 12
#define NUM_TEMP_INPUTS 64
#define NUM_FANS 10
// sane defaults when user provides unexpected values
#define MIN_FAN_SPEED_DEFAULT 500
#define MAX_FAN_SPEED_DEFAULT 6500

int polling_interval = 1;

t_sensors *sensors = NULL;
t_fans *fans = NULL;
char applesmc_path[PATH_MAX];
char applesmc_fan_path[PATH_MAX];
/* Newer kernels register applesmc through the hwmon core: the fan files move
 * to <applesmc>/hwmon/hwmonN/, fanN_output becomes fanN_target and
 * fanN_manual becomes pwmN_enable (1 = manual, 2 = automatic). */
char applesmc_pwm_path[PATH_MAX];
int applesmc_hwmon_layout = 0;


char *smprintf(const char *fmt, ...)
{
    char *buf;
    int cnt;
    va_list ap;

    // find buffer length
    va_start(ap, fmt);
    cnt = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (cnt < 0) {
        return NULL;
    }

    // create and write to buffer
    buf = malloc(cnt + 1);
    va_start(ap, fmt);
    vsnprintf(buf, cnt + 1, fmt, ap);
    va_end(ap);
    return buf;
}

bool is_modern_sensors_path()
{
    struct utsname kernel;
    uname(&kernel);

    char *str_kernel_version;
    str_kernel_version = strtok(kernel.release, ".");

    if (atoi(str_kernel_version) < 3) {
        mbp_log(LOG_ERR, "mbpfan detected a pre-3.x.x linux kernel. Detected version: %s. Exiting.\n", kernel.release);
        exit(EXIT_FAILURE);
    }

    int counter;

    for (counter = 0; counter < NUM_HWMONS; counter++) {
        int temp;
        for (temp = 1; temp < NUM_TEMP_INPUTS; ++temp) {
            char *path = smprintf("/sys/devices/platform/coretemp.0/hwmon/hwmon%d/temp%d_input", counter, temp);
            int res = access(path, R_OK);
            free(path);
            if (res == 0) {
                return 1;
            }
        }
    }

    return 0;
}

t_sensors *retrieve_sensors()
{
    t_sensors *sensors_head = NULL;
    t_sensors *s = NULL;

    char *path = NULL;
    char *path_begin = NULL;

    const char *path_end = "_input";
    int sensors_found = 0;

    if (!is_modern_sensors_path()) {
        if (verbose) {
            mbp_log(LOG_INFO, "Using legacy path for kernel < 3.15.0");
        }

        path_begin = strdup("/sys/devices/platform/coretemp.0/temp");

    } else {

        if (verbose) {
            mbp_log(LOG_INFO, "Using new sensor path for kernel >= 3.15.0 or some CentOS versions with kernel 3.10.0 ");
        }

        // loop over up to 6 processors
        int processor;
        for (processor = 0; processor < NUM_PROCESSORS; processor++) {

            if (path_begin != NULL) {
                free(path_begin);
            }
            path_begin = smprintf("/sys/devices/platform/coretemp.%d/hwmon/hwmon", processor);

            int counter;
            for (counter = 0; counter < NUM_HWMONS; counter++) {

                char *hwmon_path = smprintf("%s%d", path_begin, counter);

                int res = access(hwmon_path, R_OK);
                if (res == 0) {

                    free(path_begin);
                    path_begin = smprintf("%s/temp", hwmon_path);

                    if (verbose) {
                        mbp_log(LOG_INFO, "Found hwmon path at %s", path_begin);
                    }

                    free(hwmon_path);
                    break;
                }

                free(hwmon_path);
            }

            int core = 0;
            for (core = 0; core < NUM_TEMP_INPUTS; core++) {
                path = smprintf("%s%d%s", path_begin, core, path_end);

                FILE *file = fopen(path, "r");

                if (file != NULL) {
                    s = (t_sensors *)malloc(sizeof(t_sensors));
                    s->path = strdup(path);
                    fscanf(file, "%u", &s->temperature);

                    if (sensors_head == NULL) {
                        sensors_head = s;
                        sensors_head->next = NULL;

                    } else {
                        t_sensors *tmp = sensors_head;

                        while (tmp->next != NULL) {
                            tmp = tmp->next;
                        }

                        tmp->next = s;
                        tmp->next->next = NULL;
                    }

                    s->file = file;
                    sensors_found++;
                }

                free(path);
                path = NULL;
            }
        }
    }

    if (verbose) {
        mbp_log(LOG_INFO, "Found %d sensors", sensors_found);
    }

    if (sensors_found == 0) {
        mbp_log(LOG_CRIT, "mbpfan could not detect any temp sensor. Please contact the developer.");
        exit(EXIT_FAILURE);
    }

    free(path_begin);
    path_begin = NULL;

    return sensors_head;
}

static int read_value(const char *path)
{
    int value = -1;
    FILE *file = fopen(path, "r");
    if (file != NULL) {
        fscanf(file, "%d", &value);
        fclose(file);
    }
    return value;
}

static void read_value_str(const char *path, char *str, size_t len)
{
    str[0] = '\0';
    FILE *file = fopen(path, "r");
    if (file != NULL) {
        if (fgets(str, len, file) == NULL) {
            str[0] = '\0';
        }
        fclose(file);
    }
}

static void trim_trailing_whitespace(char *str)
{
    for (ssize_t i = strlen(str) - 1; i >= 0; --i) {
        if (!isspace((unsigned char)str[i])) {
            break;
        }
        str[i] = '\0';
    }
}

t_fans *retrieve_fans()
{
    t_fans *fans_head = NULL;
    t_fans *fan = NULL;

    char *path_output = NULL;
    char *path_label = NULL;
    char *path_manual = NULL;
    char *path_fan_max = NULL;
    char *path_fan_min = NULL;

    const char *path_begin = (const char *) &applesmc_fan_path;
    const char *path_output_end = applesmc_hwmon_layout ? "_target" : "_output";
    const char *path_label_end = "_label";
    const char *path_man_end = "_manual";
    const char *path_max_speed = "_max";
    const char *path_min_speed = "_min";

    int counter = 0;
    int fans_found = 0;
    int fans_present = 0;

    for (counter = 0; counter < NUM_FANS; counter++) {

        path_output = smprintf("%s%d%s", path_begin, counter, path_output_end);
        path_label = smprintf("%s%d%s", path_begin, counter, path_label_end);
        if (applesmc_hwmon_layout) {
            path_manual = smprintf("%s%d_enable", (const char *) &applesmc_pwm_path, counter);
        } else {
            path_manual = smprintf("%s%d%s", path_begin, counter, path_man_end);
        }
        path_fan_min = smprintf("%s%d%s", path_begin, counter, path_min_speed);
        path_fan_max = smprintf("%s%d%s", path_begin, counter, path_max_speed);

        /* Open without O_CREAT, unlike fopen(path, "w"): a missing sysfs
         * file then fails with ENOENT instead of EACCES. */
        FILE *file = NULL;
        int fd = open(path_output, O_WRONLY);
        if (fd >= 0 || errno != ENOENT) {
            fans_present++;
            if (fd >= 0) {
                file = fdopen(fd, "w");
            }
            if (file == NULL) {
                mbp_log(LOG_ERR, "Cannot open %s: %s. Ignoring fan %d.", path_output, strerror(errno), counter);
                if (fd >= 0) {
                    close(fd);
                }
            }
        }

        if (file != NULL && applesmc_hwmon_layout && access(path_manual, W_OK) != 0) {
            /* Without pwmN_enable the SMC stays in control and would ignore
             * the speeds written to fanN_target. */
            mbp_log(LOG_ERR, "Cannot write %s: %s. Ignoring fan %d.", path_manual, strerror(errno), counter);
            fclose(file);
            file = NULL;
        }

        if (file != NULL) {
            fan = (t_fans *)malloc(sizeof(t_fans));
            fan->fan_output_path = strdup(path_output);
            fan->fan_manual_path = strdup(path_manual);
            fan->fan_id = counter;

            int fan_speed = read_value(path_fan_min);
            if (fan_speed == -1 || fan_speed < MIN_FAN_SPEED_DEFAULT)
                fan->fan_min_speed = MIN_FAN_SPEED_DEFAULT;
            else
                fan->fan_min_speed = fan_speed;

            fan_speed = read_value(path_fan_max);
            if (fan_speed == -1 || fan_speed > MAX_FAN_SPEED_DEFAULT)
                fan->fan_max_speed = MAX_FAN_SPEED_DEFAULT;
            else
                fan->fan_max_speed = fan_speed;

            size_t max_label_len = 64;
            fan->label = malloc(max_label_len);
            read_value_str(path_label, fan->label, max_label_len);
            trim_trailing_whitespace(fan->label);

            fan->old_speed = 0;
            fan->target_mismatch_logged = false;

            if (fans_head == NULL) {
                fans_head = fan;
                fans_head->next = NULL;

            } else {
                t_fans *tmp = fans_head;

                while (tmp->next != NULL) {
                    tmp = tmp->next;
                }

                tmp->next = fan;
                tmp->next->next = NULL;
            }

            fan->file = file;
            fans_found++;
        }
        free(path_fan_min);
        path_fan_min = NULL;
        free(path_label);
        path_label = NULL;
        free(path_fan_max);
        path_fan_max = NULL;
        free(path_output);
        path_output = NULL;
        free(path_manual);
        path_manual = NULL;
    }

    if (verbose) {
        mbp_log(LOG_INFO, "Found %d fans", fans_found);
    }

    if (fans_found == 0) {
        if (fans_present == 0) {
            mbp_log(LOG_CRIT, "mbpfan could not detect any fan: no %sN%s file exists. "
                    "This Mac may have no fan, like the 12-inch MacBook, "
                    "or this version of mbpfan may not support the applesmc layout of this kernel.",
                    path_begin, path_output_end);
        } else {
            mbp_log(LOG_CRIT, "mbpfan found %d fan(s) but could not control any. "
                    "See the errors above; mbpfan needs to run as root.", fans_present);
        }
        exit(EXIT_FAILURE);
    }

    return fans_head;
}

static void set_fan_mode(t_fans *fan, int mode)
{
    FILE *file = fopen(fan->fan_manual_path, "rw+");

    if (file != NULL) {
        fprintf(file, "%d", mode);
        fclose(file);
    }
}

static void set_fans_mode(t_fans *fans, int mode)
{
    t_fans *tmp = fans;

    while (tmp != NULL) {
        set_fan_mode(tmp, mode);
        tmp = tmp->next;
    }
}

void set_fans_man(t_fans *fans)
{

    set_fans_mode(fans, 1);
}

void set_fans_auto(t_fans *fans)
{

    set_fans_mode(fans, applesmc_hwmon_layout ? 2 : 0);
}

/* The SMC does not keep the requested speed across a change of mode, so
 * after the fans are put back in manual mode, e.g. on resume from suspend,
 * the last speed has to be written again. */
static void reapply_fan_speeds(t_fans *fans)
{
    t_fans *tmp = fans;

    while (tmp != NULL) {
        int speed = tmp->old_speed;

        if (speed != 0) {
            tmp->old_speed = 0;
            set_fan_speed(tmp, speed);
        }

        tmp = tmp->next;
    }
}

t_sensors *refresh_sensors(t_sensors *sensors)
{
    t_sensors *tmp = sensors;

    while (tmp != NULL) {
        char buf[16];
        ssize_t len = -1;

        if (tmp->file != NULL) {
            len = pread(fileno(tmp->file), buf, sizeof(buf) - 1, /*offset=*/0);
        }

        if (len < 0) {
            /* coretemp removes a core's files while the CPU is offline, as
             * all but the boot CPU are during suspend, and creates new ones
             * when it comes back. Reads from the old file then fail, and the
             * last temperature read before suspend, possibly under load,
             * would drive the fans until mbpfan restarts. Open the path
             * again; until that works, leave the core out of the maximum. */
            if (tmp->file != NULL) {
                fclose(tmp->file);
            }
            tmp->file = fopen(tmp->path, "r");
            if (tmp->file != NULL) {
                len = pread(fileno(tmp->file), buf, sizeof(buf) - 1, /*offset=*/0);
            }
        }

        if (len >= 0) {
            buf[len] = '\0';
            tmp->temperature = strtod(buf, NULL);
        } else {
            tmp->temperature = 0;
        }

        tmp = tmp->next;
    }

    return sensors;
}

/* How far the fan target the SMC holds may drift from the speed mbpfan last
 * wrote before mbpfan writes it again. The SMC stores targets in fixed point,
 * so a read can differ from the write by a few rpm. */
#define FAN_TARGET_TOLERANCE 50

/* Controls the speed of a fan */
void set_fan_speed(t_fans *fan, int speed)
{
    if (fan == NULL || fan->file == NULL) {
        return;
    }

    if (fan->old_speed == speed) {
        /* The SMC can replace the target without a change of mode, and the
         * write below is skipped while the speed is unchanged, so read the
         * target back. */
        int target = read_value(fan->fan_output_path);

        if (target < 0 || abs(target - speed) <= FAN_TARGET_TOLERANCE) {
            fan->target_mismatch_logged = false;
            return;
        }

        if (!fan->target_mismatch_logged) {
            mbp_log(LOG_WARNING, "Fan %d target is %d rpm, expected %d. Setting it again.", fan->fan_id, target, speed);
            fan->target_mismatch_logged = true;
        }
        set_fan_mode(fan, 1);
    }

    char buf[16];
    int len = snprintf(buf, sizeof(buf), "%d", speed);
    int res = pwrite(fileno(fan->file), buf, len, /*offset=*/0);
    if (res == -1) {
        perror("Could not set fan speed");
    }
    fan->old_speed = speed;
}

void set_fan_minimum_speed(t_fans *fans)
{
    t_fans *tmp = fans;

    while (tmp != NULL) {
        set_fan_speed(tmp, tmp->fan_min_speed);
        tmp = tmp->next;
    }
}
unsigned short get_temp(t_sensors *sensors)
{
    sensors = refresh_sensors(sensors);
    unsigned int temp = 0;

    t_sensors *tmp = sensors;

    while (tmp != NULL) {
        temp = max(temp, tmp->temperature);
        tmp = tmp->next;
    }

    return temp / 1000;
}

void retrieve_settings(const char *settings_path, t_fans *fans)
{
    Settings *settings = NULL;
    int result = 0;
    FILE *f = NULL;

    if (settings_path == NULL) {
        f = fopen("/etc/mbpfan.conf", "r");

    } else {
        f = fopen(settings_path, "r");
    }

    if (f == NULL) {
        /* Could not open configfile */
        if (verbose) {
            mbp_log(LOG_INFO, "Couldn't open configfile, using defaults");
        }

    } else {
        settings = settings_open(f);
        fclose(f);

        if (settings == NULL) {
            /* Could not read configfile */
            if (verbose) {
                mbp_log(LOG_WARNING, "Couldn't read configfile");
            }

        } else {

            t_fans *fan = fans;

            while (fan != NULL) {

                char *config_key;
                config_key = smprintf("min_fan%d_speed", fan->fan_id);
                /* Read configfile values */
                result = settings_get_int(settings, "general", config_key);
                if (result != 0) {
                    fan->fan_min_speed = result;
                }
                free(config_key);

                config_key = smprintf("max_fan%d_speed", fan->fan_id);
                result = settings_get_int(settings, "general", config_key);

                if (result != 0) {
                    fan->fan_max_speed = result;
                }
                free(config_key);
                fan = fan->next;
            }
            result = settings_get_int(settings, "general", "low_temp");

            if (result != 0) {
                low_temp = result;
            }

            result = settings_get_int(settings, "general", "high_temp");

            if (result != 0) {
                high_temp = result;
            }

            result = settings_get_int(settings, "general", "max_temp");

            if (result != 0) {
                max_temp = result;
            }

            result = settings_get_int(settings, "general", "polling_interval");

            if (result != 0) {
                polling_interval = result;
            }

            /* Destroy the settings object */
            settings_delete(settings);
        }
    }
}

void check_requirements(const char *program_path)
{

    /**
     * Check for root
     */

    uid_t uid = getuid(), euid = geteuid();

    if (uid != 0 || euid != 0) {
        mbp_log(LOG_ERR, "%s needs root privileges. Please run %s as root. Exiting.", program_path, program_path);
        exit(EXIT_FAILURE);
    }

    /**
     * Check for coretemp and applesmc modules
     */
    DIR *dir = opendir(CORETEMP_PATH);

    if (dir == NULL) {
        mbp_log(LOG_ERR, "%s needs coretemp support. Please either load it or build it into the kernel. Exiting.", program_path);
        exit(EXIT_FAILURE);
    }

    closedir(dir);
    memset(&applesmc_path, 0, PATH_MAX);
    memset(&applesmc_fan_path, 0, PATH_MAX);

    dir = opendir(APPLESMC_PATH);

    if (dir != NULL) {
        strncpy((char *) &applesmc_path, APPLESMC_PATH, PATH_MAX);
        closedir(dir);
    } else {
        /**
        * Check for alternate ACPI device path for newer macbooks
        */
        dir = opendir(ALT_APPLESMC_PATH);
        if (dir != NULL) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (strncmp("APP", (const char *) &ent->d_name, 3) == 0) {
                    snprintf((char *) &applesmc_path, PATH_MAX, "%s/%s", ALT_APPLESMC_PATH, (char *) &ent->d_name);
                    break;
                }
            }
            closedir(dir);
        }
    }

    if (strlen(applesmc_path) != 0) {
        strncpy((char *) &applesmc_fan_path, (char *) &applesmc_path, PATH_MAX);
        strcat((char *) &applesmc_fan_path, "/fan");

        /**
        * Check for the hwmon layout, unless the legacy files are present
        */
        memset(&applesmc_pwm_path, 0, PATH_MAX);
        char *legacy = smprintf("%s1_output", (char *) &applesmc_fan_path);
        int has_legacy = access(legacy, F_OK) == 0;
        free(legacy);
        char *hwmon_root = smprintf("%s/hwmon", (char *) &applesmc_path);
        dir = has_legacy ? NULL : opendir(hwmon_root);
        if (dir != NULL) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (strncmp("hwmon", (const char *) &ent->d_name, 5) != 0) {
                    continue;
                }
                char *probe = smprintf("%s/%s/fan1_target", hwmon_root, (char *) &ent->d_name);
                int found = access(probe, F_OK) == 0;
                free(probe);
                if (found) {
                    snprintf((char *) &applesmc_fan_path, PATH_MAX, "%s/%s/fan", hwmon_root, (char *) &ent->d_name);
                    snprintf((char *) &applesmc_pwm_path, PATH_MAX, "%s/%s/pwm", hwmon_root, (char *) &ent->d_name);
                    applesmc_hwmon_layout = 1;
                    break;
                }
            }
            closedir(dir);
        }
        free(hwmon_root);
        if (verbose && applesmc_hwmon_layout) mbp_log(LOG_INFO, "applesmc hwmon fan path: %s", (char *) &applesmc_fan_path);
        if (verbose) mbp_log(LOG_INFO, "applesmc device path: %s", (char *) &applesmc_path);

    } else {
        mbp_log(LOG_ERR, "%s needs applesmc support. Please either load it or build it into the kernel. Exiting.", program_path);
        exit(EXIT_FAILURE);
    }
}

int get_max_mhz(void)
{
    int max_mhz = -1;
    DIR *dir = opendir("/sys/devices/system/cpu");
    if (dir == NULL) {
        return -1;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "cpu", 3) != 0 || strcmp(ent->d_name, "cpufreq") == 0 || strcmp(ent->d_name, "cpuidle") == 0) {
            continue;
        }
        char *path = smprintf("/sys/devices/system/cpu/%s/cpufreq/scaling_cur_freq", ent->d_name);
        max_mhz = max(max_mhz, read_value(path) / 1000);
        free(path);
    }
    closedir(dir);
    return max_mhz;
}

void mbpfan()
{
    int old_temp, new_temp, fan_speed, steps;
    int temp_change;

    sensors = retrieve_sensors();
    fans = retrieve_fans();

    retrieve_settings(NULL, fans);

    t_fans *fan = fans;
    while (fan != NULL) {

        if (fan->fan_min_speed > fan->fan_max_speed) {
            mbp_log(LOG_ERR, "Invalid fan speeds: %d %d", fan->fan_min_speed, fan->fan_max_speed);
            exit(EXIT_FAILURE);
        }
        fan = fan->next;
    }

    if (low_temp > high_temp || high_temp > max_temp) {
        mbp_log(LOG_ERR, "Invalid temperatures: %d %d %d", low_temp, high_temp, max_temp);
        exit(EXIT_FAILURE);
    }

    set_fans_man(fans);

    new_temp = get_temp(sensors);
    set_fan_minimum_speed(fans);

    fan = fans;
    while (fan != NULL) {

        fan->step_up = (float)(fan->fan_max_speed - fan->fan_min_speed) / (float)((max_temp - high_temp) * (max_temp - high_temp + 1) / 2.0);

        fan->step_down = (float)(fan->fan_max_speed - fan->fan_min_speed) / (float)((max_temp - low_temp) * (max_temp - low_temp + 1) / 2.0);
        fan = fan->next;
    }

recalibrate:
    if (verbose) {
        mbp_log(LOG_INFO, "Sleeping for 2 seconds to get first temp delta");
    }
    sleep(2);

    while (1) {
        if (do_exit) {
            syslog(LOG_WARNING, "Received SIGTERM, SIGQUIT, or SIGINT signal.");
            cleanup_and_exit(EXIT_SUCCESS);
        }

        if (do_reload) {
            syslog(LOG_WARNING, "Received SIGHUP signal.");
            retrieve_settings(NULL, fans);
            do_reload = 0;
        }

        old_temp = new_temp;
        new_temp = get_temp(sensors);

        fan = fans;

        while (fan != NULL) {
            fan_speed = fan->old_speed;

            if (new_temp >= max_temp && fan->old_speed != fan->fan_max_speed) {
                fan_speed = fan->fan_max_speed;
            }

            if (new_temp <= low_temp && fan_speed != fan->fan_min_speed) {
                fan_speed = fan->fan_min_speed;
            }

            temp_change = new_temp - old_temp;

            if (temp_change > 0 && new_temp > high_temp && new_temp < max_temp) {
                steps = (new_temp - high_temp) * (new_temp - high_temp + 1) / 2;
                fan_speed = max(fan_speed, ceil(fan->fan_min_speed + steps * fan->step_up));
            }

            if (temp_change < 0 && new_temp > low_temp && new_temp < max_temp) {
                steps = (max_temp - new_temp) * (max_temp - new_temp + 1) / 2;
                fan_speed = min(fan_speed, floor(fan->fan_max_speed - steps * fan->step_down));
            }

            if (verbose) {
                mbp_log(LOG_INFO, "Old Temp: %d New Temp: %d Fan: %s Speed: %d Max MHz: %d", old_temp, new_temp, fan->label, fan_speed, get_max_mhz());
            }

            set_fan_speed(fan, fan_speed);
            fan = fan->next;
        }

        if (verbose) {
            mbp_log(LOG_INFO, "Sleeping for %d seconds", polling_interval);
        }

        time_t before_sleep = time(NULL);

        // call nanosleep instead of sleep to avoid rt_sigprocmask and
        // rt_sigaction
        struct timespec ts;
        ts.tv_sec = polling_interval;
        ts.tv_nsec = 0;
        nanosleep(&ts, NULL);

        time_t after_sleep = time(NULL);
        if (after_sleep - before_sleep > 2 * polling_interval) {
            mbp_log(LOG_INFO, "Clock skew detected - slept for %ld seconds but expected %d", after_sleep - before_sleep, polling_interval);
            set_fans_man(fans);
            reapply_fan_speeds(fans);
            goto recalibrate;
        }
    }
}

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <ncurses.h>
#include <dirent.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/select.h>
#include <errno.h>
#include <json-c/json.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <locale.h>

#define MPV_SOCKET "/tmp/mpv_socket"
#define MAX_FILES 1024
#define MAX_PATH_LEN 512

static char *music_files[MAX_FILES];
static int music_count = 0;
static int current_index = 0;
static int paused = 0;
static double last_duration = 0.0;

// podpora formátů
static int has_extension(const char *name) {
    static const char *ext[] = {".mp3", ".flac", ".ogg", ".wav", ".m4a"};
    size_t nl = strlen(name);
    for (size_t i = 0; i < sizeof(ext)/sizeof(ext[0]); i++) {
        size_t el = strlen(ext[i]);
        if (nl >= el && strcasecmp(name + nl - el, ext[i]) == 0)
            return 1;
    }
    return 0;
}

// rekurzivní načtení hudebních souborů
static void load_music_files(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) return;

    struct dirent *entry;
    char filepath[MAX_PATH_LEN];
    struct stat st;

    while ((entry = readdir(dir)) && music_count < MAX_FILES) {
        if (entry->d_name[0] == '.') continue;
        snprintf(filepath, sizeof(filepath), "%s/%s", path, entry->d_name);
        if (stat(filepath, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                load_music_files(filepath);
            } else if (S_ISREG(st.st_mode) && has_extension(entry->d_name)) {
                music_files[music_count++] = strdup(filepath);
            }
        }
    }
    closedir(dir);
}

// připojení k mpv IPC socketu
static int connect_ipc(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);

    for (int i = 0; i < 50; i++) {
        if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) == 0)
            return fd;
        if (errno == ENOENT) usleep(50000);
        else break;
    }
    close(fd);
    return -1;
}

static void send_command(int fd, const char *cmd) {
    if (fd < 0) return;
    write(fd, cmd, strlen(cmd));
    write(fd, "\n", 1);
}

static void play_file(int fd, const char *file) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "{\"command\": [\"loadfile\", \"%s\"]}", file);
    send_command(fd, cmd);
}

// posun o 10 sekund
static void seek_relative(int fd, int seconds) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "{\"command\": [\"seek\", %d, \"relative\"]}", seconds);
    send_command(fd, cmd);
}

static char *get_current_song(int fd) {
    static char song[512] = "";
    const char *cmd = "{\"command\": [\"get_property\", \"filename\"]}";
    send_command(fd, cmd);

    fd_set rfds;
    struct timeval tv = {0, 100000};
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);

    if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0)
        return song[0] ? song : "waiting...";

    char buffer[1024];
    int n = read(fd, buffer, sizeof(buffer) - 1);
    if (n <= 0) return song[0] ? song : "waiting...";
    buffer[n] = 0;

    struct json_object *parsed = json_tokener_parse(buffer);
    if (!parsed) return song;

    struct json_object *data = NULL;
    if (json_object_object_get_ex(parsed, "data", &data)) {
        snprintf(song, sizeof(song), "%s", json_object_get_string(data));
    }
    json_object_put(parsed);
    return song;
}

static void get_playback_time(int fd, double *pos, double *dur) {
    *pos = 0.0;
    *dur = last_duration;

    const char *cmd_pos = "{\"command\": [\"get_property\", \"time-pos\"]}";
    const char *cmd_dur = "{\"command\": [\"get_property\", \"duration\"]}";
    send_command(fd, cmd_pos);
    send_command(fd, cmd_dur);

    fd_set rfds;
    struct timeval tv = {0, 100000};
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);

    char buffer[1024];
    int ret = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ret > 0) {
        int n = read(fd, buffer, sizeof(buffer) - 1);
        if (n > 0) {
            buffer[n] = 0;
            struct json_object *parsed = json_tokener_parse(buffer);
            if (parsed) {
                struct json_object *data = NULL;
                if (json_object_object_get_ex(parsed, "data", &data))
                    *pos = json_object_get_double(data);
                json_object_put(parsed);
            }
        }
    }

    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    ret = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ret > 0) {
        int n = read(fd, buffer, sizeof(buffer) - 1);
        if (n > 0) {
            buffer[n] = 0;
            struct json_object *parsed = json_tokener_parse(buffer);
            if (parsed) {
                struct json_object *data = NULL;
                if (json_object_object_get_ex(parsed, "data", &data)) {
                    *dur = json_object_get_double(data);
                    if (*dur > 0.0) last_duration = *dur;
                }
                json_object_put(parsed);
            }
        }
    }
}

static char *select_music_folder(const char *base_path) {
    static char selected[512];
    char cmd[1024];
    FILE *fp;

    snprintf(cmd, sizeof(cmd),
             "find '%s' -mindepth 1 -maxdepth 1 -type d -printf '%%f\\n' | rofi -dmenu -p 'Select playlist:'",
             base_path);

    fp = popen(cmd, "r");
    if (!fp) return NULL;
    if (!fgets(selected, sizeof(selected), fp)) {
        pclose(fp);
        return NULL;
    }
    pclose(fp);
    selected[strcspn(selected, "\n")] = 0;

    static char full_path[1024];
    snprintf(full_path, sizeof(full_path), "%s/%s", base_path, selected);
    return full_path;
}

static void format_time(double sec, char *out, size_t size) {
    if (sec <= 0.0) snprintf(out, size, "--:--");
    else snprintf(out, size, "%02d:%02d", (int)(sec / 60), (int)((int)sec % 60));
}

int main() {
    setlocale(LC_ALL, "");
    signal(SIGPIPE, SIG_IGN);

    const char *base_music_path = "/home/dl/Hudba";
    char *music_folder = select_music_folder(base_music_path);
    if (!music_folder) {
        printf("No folder selected.\n");
        return 1;
    }

    load_music_files(music_folder);
    if (music_count == 0) {
        printf("No music found.\n");
        return 1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        execlp("mpv", "mpv", "--idle",
               "--input-ipc-server=/tmp/mpv_socket",
               "--no-terminal", "--quiet", (char *)NULL);
        _exit(1);
    }

    int ipc_fd = -1;
    for (int i = 0; i < 100; i++) {
        if (access(MPV_SOCKET, F_OK) == 0) {
            ipc_fd = connect_ipc(MPV_SOCKET);
            if (ipc_fd >= 0) break;
        }
        usleep(50000);
    }

    play_file(ipc_fd, music_files[current_index]);

    initscr();
    noecho();
    cbreak();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);

    while (1) {
        clear();
        mvprintw(0, 2, "Dzankerer's MPV TUI player verze 1.1");

        char *song = get_current_song(ipc_fd);
        double pos = 0.0, dur = 0.0;
        get_playback_time(ipc_fd, &pos, &dur);

        char time_str[16], dur_str[16];
        format_time(pos, time_str, sizeof(time_str));
        format_time(dur, dur_str, sizeof(dur_str));

        mvprintw(2, 2, "Now playing: %s", song);
        mvprintw(3, 2, "State: %s | %s / %s",
                 paused ? "PAUSED" : "PLAYING", time_str, dur_str);
        mvprintw(5, 2, "Controls: ← prev | → next | SPACE pause | L reload | q quit | Shift+←/→ seek ±10s");

        int y_max, x_max;
        getmaxyx(stdscr, y_max, x_max);

        // seznam skladeb dole
        int list_start = y_max - (music_count < 10 ? music_count : 10) - 1;
        for (int i = 0; i < music_count && i < 10; i++) {
            int idx = (current_index + i) % music_count;
            mvprintw(list_start + i, 2, "%c %s", idx == current_index ? '>' : ' ', music_files[idx]);
        }

        refresh();
        int ch = getch();
        if (ch == 'q') break;
        else if (ch == ' ') {
            send_command(ipc_fd, "{\"command\": [\"cycle\", \"pause\"]}");
            paused = !paused;
        } else if (ch == KEY_RIGHT) {
            current_index = (current_index + 1) % music_count;
            play_file(ipc_fd, music_files[current_index]);
        } else if (ch == KEY_LEFT) {
            current_index = (current_index - 1 + music_count) % music_count;
            play_file(ipc_fd, music_files[current_index]);
        } else if (ch == 'L' || ch == 'l') {
            for (int i = 0; i < music_count; i++) free(music_files[i]);
            music_count = 0;
            music_folder = select_music_folder(base_music_path);
            if (music_folder) {
                load_music_files(music_folder);
                current_index = 0;
                play_file(ipc_fd, music_files[current_index]);
            }
        } else if (ch == KEY_SRIGHT) {
            seek_relative(ipc_fd, 10);
        } else if (ch == KEY_SLEFT) {
            seek_relative(ipc_fd, -10);
        }

        usleep(200000);
    }

    endwin();
    close(ipc_fd);
    kill(pid, SIGTERM);
    for (int i = 0; i < music_count; i++) free(music_files[i]);
    return 0;
}

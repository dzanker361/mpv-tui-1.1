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
#include <ctype.h>
#include <time.h>
#include <fcntl.h>

#define MPV_SOCKET "/tmp/mpv_socket"
#define MAX_FILES 1024
#define MAX_PATH_LEN 512
#define STATE_FILE "/home/dl/.mpv_tui_state"
#define METADATA_UPDATE_INTERVAL 3 // Update metadata every 3 seconds
#define UI_REFRESH_DELAY 50000 // 50ms = 20 FPS

static char *music_files[MAX_FILES];
static int music_count = 0;
static int current_index = 0;
static int paused = 0;
static double last_duration = 0.0;

static char media_title[256] = "";
static char media_artist[256] = "";
static char media_album[256] = "";

// Playlist scrolling - will be dynamic
static int playlist_offset = 0;
static int playlist_window_size = 10; // Will be recalculated

static int focus = 0;
static int focus_idx = 0;

// Flags for radio mode and radio selection
static int is_radio_mode = 0;

// Metadata caching
static time_t last_metadata_update = 0;

// Define radios and their URLs
#define RADIO_COUNT 5
static const char *radio_names[RADIO_COUNT] = {
    "Radio Beat",
    "Radio Kiss",
    "Radio 1",
    "Oldies Radio",
    "Frekvence 1"
};
static const char *radio_urls[RADIO_COUNT] = {
    "http://icecast2.play.cz:8000/radiobeat128.mp3",
    "http://icecast7.play.cz:8000/kiss128.mp3",
    "http://icecast1.play.cz/radio1.mp3",
    "http://ice.abradio.cz/oldiesradio128.mp3",
    "https://ice.actve.net/fm-frekvence1-128"
};

// Save current state: playlist path, current index, position, radio mode
static void save_state(const char *playlist_path, int index, double position) {
    FILE *f = fopen(STATE_FILE, "w");
    if (!f) return;
    char *old_locale = setlocale(LC_NUMERIC, NULL);
    setlocale(LC_NUMERIC, "C");
    fprintf(f, "%s\n%d\n%.6f\n%d\n", playlist_path, index, position, is_radio_mode);
    setlocale(LC_NUMERIC, old_locale);
    fclose(f);
}

// Load state including radio mode flag
static int load_state(char *buf, size_t buflen, int *index_out, double *position_out) {
    FILE *f = fopen(STATE_FILE, "r");
    if (!f) return 0;
    if (!fgets(buf, (int)buflen, f)) {
        fclose(f);
        return 0;
    }
    buf[strcspn(buf, "\n")] = 0;
    int radio_mode_flag = 0;
    if (fscanf(f, "%d", index_out) != 1 ||
        fscanf(f, "%lf", position_out) !=1 ||
        fscanf(f, "%d", &radio_mode_flag) != 1) {
        fclose(f);
        return 0;
    }
    is_radio_mode = radio_mode_flag;
    fclose(f);
    return 1;
}

static int has_extension(const char *name) {
    if (strncasecmp(name, "http://", 7) == 0 || strncasecmp(name, "https://", 8) == 0)
        return 1;

    static const char *ext[] = {".mp3", ".flac", ".ogg", ".wav", ".m4a"};
    size_t nl = strlen(name);
    for (size_t i = 0; i < sizeof(ext) / sizeof(ext[0]); i++) {
        size_t el = strlen(ext[i]);
        if (nl >= el && strcasecmp(name + nl - el, ext[i]) == 0)
            return 1;
    }
    return 0;
}

static void load_music_files(const char *path) {
    DIR *dir = opendir(path);
    if (!dir)
        return;

    struct dirent *entry;
    char filepath[MAX_PATH_LEN];
    struct stat st;

    while ((entry = readdir(dir)) && music_count < MAX_FILES) {
        if (entry->d_name[0] == '.')
            continue;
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

static int connect_ipc(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    // Set socket to non-blocking
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);

    for (int i = 0; i < 50; i++) {
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            return fd;
        }
        if (errno == ENOENT || errno == EINPROGRESS) {
            usleep(50000);
        } else {
            break;
        }
    }
    close(fd);
    return -1;
}

static void send_command(int fd, const char *cmd) {
    if (fd < 0)
        return;
    write(fd, cmd, strlen(cmd));
    write(fd, "\n", 1);
}

static void play_file(int fd, const char *file) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "{\"command\": [\"loadfile\", \"%s\", \"replace\"]}", file);
    send_command(fd, cmd);
}

static void seek_absolute(int fd, double seconds) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "{\"command\": [\"seek\", %f, \"absolute\"]}", seconds);
    send_command(fd, cmd);
}

static void seek_relative(int fd, int seconds) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "{\"command\": [\"seek\", %d, \"relative\"]}", seconds);
    send_command(fd, cmd);
}

static void get_playback_time(int fd, double *pos, double *dur) {
    *pos = 0.0;
    *dur = last_duration;

    const char *cmd_pos = "{\"command\": [\"get_property\", \"time-pos\"]}";
    const char *cmd_dur = "{\"command\": [\"get_property\", \"duration\"]}";
    send_command(fd, cmd_pos);
    send_command(fd, cmd_dur);

    fd_set rfds;
    struct timeval tv = {0, 10000}; // Very short timeout - 10ms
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
    tv.tv_usec = 10000;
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
                    if (*dur > 0.0)
                        last_duration = *dur;
                }
                json_object_put(parsed);
            }
        }
    }
}

static void update_metadata(int fd) {
    time_t now = time(NULL);
    // Only update metadata every METADATA_UPDATE_INTERVAL seconds
    if (now - last_metadata_update < METADATA_UPDATE_INTERVAL)
        return;

    last_metadata_update = now;

    const char *cmd_title = "{\"command\": [\"get_property\", \"media-title\"]}";
    const char *cmd_artist = "{\"command\": [\"get_property\", \"metadata\"]}";

    send_command(fd, cmd_title);
    fd_set rfds;
    struct timeval tv = {0, 10000}; // Very short timeout
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    char buffer[2048];
    int ret = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ret > 0) {
        int n = read(fd, buffer, sizeof(buffer) - 1);
        if (n > 0) {
            buffer[n] = 0;
            struct json_object *parsed = json_tokener_parse(buffer);
            if (parsed) {
                struct json_object *data = NULL;
                if (json_object_object_get_ex(parsed, "data", &data)) {
                    snprintf(media_title, sizeof(media_title), "%s", json_object_get_string(data));
                } else {
                    media_title[0] = 0;
                }
                json_object_put(parsed);
            }
        }
    } else {
        media_title[0] = 0;
    }

    send_command(fd, cmd_artist);
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    tv.tv_usec = 10000;
    ret = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ret > 0) {
        int n = read(fd, buffer, sizeof(buffer) - 1);
        if (n > 0) {
            buffer[n] = 0;
            struct json_object *parsed = json_tokener_parse(buffer);
            if (parsed) {
                struct json_object *data = NULL;
                if (json_object_object_get_ex(parsed, "data", &data)) {
                    struct json_object *obj_artist = NULL;
                    struct json_object *obj_album = NULL;
                    if (json_object_object_get_ex(data, "artist", &obj_artist))
                        snprintf(media_artist, sizeof(media_artist), "%s", json_object_get_string(obj_artist));
                    else
                        media_artist[0] = 0;
                    if (json_object_object_get_ex(data, "album", &obj_album))
                        snprintf(media_album, sizeof(media_album), "%s", json_object_get_string(obj_album));
                    else
                        media_album[0] = 0;
                } else {
                    media_artist[0] = 0;
                    media_album[0] = 0;
                }
                json_object_put(parsed);
            }
        }
    } else {
        media_artist[0] = 0;
        media_album[0] = 0;
    }
}

static char *rofi_menu(const char *prompt, const char **items, int count) {
    static char selected[512];
    FILE *fp;
    
    // Use temp file instead of echo to avoid buffer issues
    const char *temp_file = "/tmp/rofi_menu_items.txt";
    FILE *temp = fopen(temp_file, "w");
    if (!temp) return NULL;
    
    for (int i = 0; i < count; i++) {
        fprintf(temp, "%s\n", items[i]);
    }
    fclose(temp);
    
    // Build command with temp file
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "cat %s | rofi -dmenu -p \"%s\"", temp_file, prompt);
    
    fp = popen(cmd, "r");
    if (!fp) {
        unlink(temp_file);
        return NULL;
    }
    
    if (!fgets(selected, sizeof(selected), fp)) {
        pclose(fp);
        unlink(temp_file);
        return NULL;
    }
    pclose(fp);
    unlink(temp_file);
    
    selected[strcspn(selected, "\n")] = 0;
    return selected;
}

static char *select_playlist_or_radio() {
    static char *folders[MAX_FILES];
    int folder_count = 0;

    DIR *dir = opendir("/home/dl/Hudba");
    if (!dir)
        return NULL;

    struct dirent *entry;
    struct stat st;
    char pathbuf[1024];

    while ((entry = readdir(dir)) && folder_count < MAX_FILES) {
        if (entry->d_name[0] == '.')
            continue;
        snprintf(pathbuf, sizeof(pathbuf), "/home/dl/Hudba/%s", entry->d_name);
        if (stat(pathbuf, &st) == 0 && S_ISDIR(st.st_mode)) {
            folders[folder_count] = strdup(entry->d_name);
            folder_count++;
        }
    }
    closedir(dir);

    folders[folder_count++] = strdup("Rádia");

    char *selected = rofi_menu("Select playlist or Rádio", (const char **)folders, folder_count);

    for (int i = 0; i < folder_count; i++)
        free(folders[i]);

    return selected;
}

static int select_radio_station() {
    char *selection = rofi_menu("Select rádio", radio_names, RADIO_COUNT);
    if (!selection)
        return -1;

    for (int i = 0; i < RADIO_COUNT; i++) {
        if (strcmp(selection, radio_names[i]) == 0)
            return i;
    }
    return -1;
}

static void format_time(double sec, char *out, size_t size) {
    if (sec <= 0.0)
        snprintf(out, size, "--:--");
    else
        snprintf(out, size, "%02d:%02d", (int)(sec / 60), (int)((int)sec % 60));
}

static void draw_progress_bar(int y, int x, double pos, double dur, int width, char *time_str, char *dur_str) {
    if (dur <= 0) {
        mvprintw(y, x, "[%-*s] %s / %s", width, "", time_str, dur_str);
        return;
    }
    int filled = (int)((pos / dur) * width);
    filled = (filled > width) ? width : filled;

    move(y, x);
    addch('[');
    for (int i = 0; i < filled; i++) {
        addstr("█");
    }
    for (int i = filled; i < width; i++) {
        addstr("░");
    }
    addch(']');
    printw(" %s / %s", time_str, dur_str);
}

static void wait_stream_ready(int fd) {
    for (int i = 0; i < 30; i++) {
        usleep(200000);
        double pos = 0.0, dur = 0.0;
        get_playback_time(fd, &pos, &dur);
        if (dur > 0.0 || is_radio_mode) {
            break;
        }
    }
}

int main() {
    setlocale(LC_ALL, "");
    signal(SIGPIPE, SIG_IGN);

    char music_folder[1024];
    int saved_index = 0;
    double saved_position = 0.0;
    int state_loaded = load_state(music_folder, sizeof(music_folder), &saved_index, &saved_position);

    char *selected = NULL;

    if (!state_loaded) {
        selected = select_playlist_or_radio();

        if (!selected) {
            printf("No selection.\n");
            return 1;
        }

        if (strcmp(selected, "Rádia") == 0) {
            int ridx = select_radio_station();
            if (ridx >= 0 && ridx < RADIO_COUNT) {
                is_radio_mode = 1;
                for (int i = 0; i < music_count; i++) {
                    free(music_files[i]);
                }
                music_count = 0;
                for (int i = 0; i < RADIO_COUNT; i++) {
                    music_files[music_count++] = strdup(radio_urls[i]);
                }
                strncpy(music_folder, "Rádia", sizeof(music_folder));
                current_index = ridx;
            } else {
                printf("No radio selected.\n");
                return 1;
            }
        } else {
            is_radio_mode = 0;
            snprintf(music_folder, sizeof(music_folder), "/home/dl/Hudba/%s", selected);
            load_music_files(music_folder);
            current_index = 0;
        }
    } else {
        if (is_radio_mode) {
            if (saved_index >= 0 && saved_index < RADIO_COUNT) {
                for (int i = 0; i < music_count; i++) free(music_files[i]);
                music_count = 0;
                for (int i = 0; i < RADIO_COUNT; i++) {
                    music_files[music_count++] = strdup(radio_urls[i]);
                }
                strncpy(music_folder, "Rádia", sizeof(music_folder));
                current_index = saved_index;
            } else {
                is_radio_mode = 0;
                load_music_files(music_folder);
                if (saved_index >= music_count) saved_index = 0;
                current_index = saved_index;
            }
        } else {
            load_music_files(music_folder);
            if (saved_index >= music_count)
                saved_index = 0;
            current_index = saved_index;
        }
    }

    if (music_count == 0) {
        printf("No music found.\n");
        return 1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        execlp("mpv", "mpv", "--idle",
               "--input-ipc-server=" MPV_SOCKET,
               "--no-terminal", "--quiet", (char *)NULL);
        _exit(1);
    }

    int ipc_fd = -1;
    for (int i = 0; i < 100; i++) {
        if (access(MPV_SOCKET, F_OK) == 0) {
            ipc_fd = connect_ipc(MPV_SOCKET);
            if (ipc_fd >= 0)
                break;
        }
        usleep(50000);
    }

    play_file(ipc_fd, music_files[current_index]);
    wait_stream_ready(ipc_fd);

    if (!is_radio_mode && state_loaded && saved_position > 0.5) {
        for (int i = 0; i < 20; i++) {
            usleep(100000);
            double test_pos = 0.0, test_dur = 0.0;
            get_playback_time(ipc_fd, &test_pos, &test_dur);
            if (test_dur > 0.0) {
                usleep(200000);
                seek_absolute(ipc_fd, saved_position);
                usleep(200000);
                break;
            }
        }
    }

    initscr();
    noecho();
    cbreak();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    curs_set(0); // Hide cursor

    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(1, COLOR_BLUE, -1);
        init_pair(2, COLOR_GREEN, -1);
        init_pair(3, COLOR_YELLOW, -1);
        init_pair(4, COLOR_CYAN, -1);
        init_pair(5, COLOR_MAGENTA, -1);
        init_pair(6, COLOR_RED, -1);
    }

    // Cache playback position to avoid redundant calls
    double cached_pos = 0.0, cached_dur = 0.0;
    int frame_counter = 0; // Only update playback time every few frames

    while (1) {
        int y_max, x_max;
        getmaxyx(stdscr, y_max, x_max);

        // Calculate dynamic playlist window size
        // Header (3 lines) + metadata (4 lines) + progress (2 lines) + separators (2 lines) = 11 lines
        // Fill the rest with playlist
        playlist_window_size = y_max - 11;
        if (playlist_window_size < 5) playlist_window_size = 5;

        // Only do full redraw when necessary
        erase();

        // Adjust offset if needed
        if (current_index < playlist_window_size)
            playlist_offset = 0;
        else
            playlist_offset = current_index - playlist_window_size + 1;

        // Hlavička UPROSTŘED
        attron(A_BOLD | COLOR_PAIR(1));
        mvprintw(0, (x_max-50)/2, "≧◔◡◔ ≦  🎵 Dzankerer's MPV TUI Player v1.7  ≧◔◡◔ ≦");
        mvprintw(1, (x_max-50)/2, "°º¤ø,¸¸,ø¤º°`°º¤ø,¸,ø¤°º¤ø,¸¸,ø¤º°`°º¤ø,¸¸,ø¤º°`°º");
        attroff(A_BOLD | COLOR_PAIR(1));

        // Ovládání UPROSTŘED
        attron(A_BOLD | COLOR_PAIR(3));
        mvprintw(2, (x_max-70)/2, "◄ [Left]  ► [Right]  ⏯ [Space]  ⏹ [s]  🔄 [L]  [TAB] List  [q] Quit");
        attroff(A_BOLD | COLOR_PAIR(3));

        // Update metadata only periodically (every 3 seconds)
        update_metadata(ipc_fd);

        // Horní oddělovací čára
        attron(COLOR_PAIR(1));
        mvhline(3, 0, '-', x_max);
        attroff(COLOR_PAIR(1));

        // Use cached title/artist/album
        const char *display_title = media_title[0] ? media_title : "N/A";

        attron(COLOR_PAIR(4));
        mvprintw(4, 2, "🎵 Title:  %-*s", x_max - 15, display_title);
        mvprintw(5, 2, "🎤 Artist: %-*s", x_max - 15, media_artist[0] ? media_artist : "N/A");
        mvprintw(6, 2, "🎼 Album:  %-*s", x_max - 15, media_album[0] ? media_album : "N/A");
        attroff(COLOR_PAIR(4));

        // Playback status and progress bar - only update every 4 frames for smoother UI
        char time_str[16], dur_str[16];
        if (frame_counter % 4 == 0) {
            get_playback_time(ipc_fd, &cached_pos, &cached_dur);
        }
        frame_counter++;

        format_time(cached_pos, time_str, sizeof(time_str));
        format_time(cached_dur, dur_str, sizeof(dur_str));

        attron(COLOR_PAIR(paused ? 6 : 5) | A_BOLD);
        mvprintw(7, 2, "▶ %-*s | State: %s", x_max - 30, display_title, paused ? "PAUSED" : "PLAYING");
        draw_progress_bar(8, 2, cached_pos, cached_dur, x_max - 20, time_str, dur_str);
        attroff(COLOR_PAIR(paused ? 6 : 5) | A_BOLD);

        // Spodní oddělovací čára
        attron(COLOR_PAIR(1));
        mvhline(9, 0, '-', x_max);
        attroff(COLOR_PAIR(1));

        // Playlist - dynamically sized to fill screen
        int list_size = (music_count < playlist_window_size) ? music_count : playlist_window_size;
        int list_start = 10;

        for (int i = 0; i < list_size; i++) {
            int idx = playlist_offset + i;
            int screen_y = list_start + i;

            if (idx >= music_count) break;
            if (screen_y >= y_max) break; // Don't draw past screen boundary

            if (focus && i == focus_idx) {
                attron(A_REVERSE);
            } else if (idx == current_index) {
                attron(COLOR_PAIR(2) | A_BOLD);
            }

            if (is_radio_mode) {
                mvprintw(screen_y, 2, "%c ▶ %-*s", (idx == current_index) ? '>' : ' ', x_max - 7, radio_names[idx]);
            } else {
                mvprintw(screen_y, 2, "%c 🎵 %-*s", (idx == current_index) ? '>' : ' ', x_max - 8, music_files[idx]);
            }

            if (focus && i == focus_idx) {
                attroff(A_REVERSE);
            } else if (idx == current_index) {
                attroff(COLOR_PAIR(2) | A_BOLD);
            }
        }

        refresh();

        int ch = getch();

        if (ch == 'q')
            break;
        else if (ch == ' ') {
            send_command(ipc_fd, "{\"command\": [\"cycle\", \"pause\"]}");
            paused = !paused;
        } else if (ch == 'p') {
            send_command(ipc_fd, "{\"command\": [\"set_property\", \"pause\", false]}");
            paused = 0;
        } else if (ch == 's') {
            send_command(ipc_fd, "{\"command\": [\"stop\"]}");
            paused = 1;
        } else if (focus) {
            if (ch == KEY_UP) {
                if (focus_idx > 0)
                    focus_idx--;
                else if (playlist_offset > 0)
                    playlist_offset--;
            } else if (ch == KEY_DOWN) {
                if (focus_idx < list_size - 1 && (playlist_offset + focus_idx + 1) < music_count)
                    focus_idx++;
                else if ((playlist_offset + list_size) < music_count)
                    playlist_offset++;
            } else if (ch == KEY_NPAGE) {
                if ((playlist_offset + list_size) < music_count) {
                    playlist_offset += playlist_window_size;
                    if (playlist_offset > music_count - list_size)
                        playlist_offset = music_count - list_size;
                }
            } else if (ch == KEY_PPAGE) {
                if (playlist_offset > 0) {
                    playlist_offset -= playlist_window_size;
                    if (playlist_offset < 0)
                        playlist_offset = 0;
                }
            } else if (ch == KEY_HOME) {
                playlist_offset = 0;
                focus_idx = 0;
            } else if (ch == KEY_END) {
                playlist_offset = (music_count > list_size) ? music_count - list_size : 0;
                focus_idx = list_size - 1;
                if (focus_idx < 0)
                    focus_idx = 0;
            } else if (ch == '\n' || ch == KEY_ENTER) {
                current_index = playlist_offset + focus_idx;
                play_file(ipc_fd, music_files[current_index]);
                wait_stream_ready(ipc_fd);
                focus = 0;
                last_metadata_update = 0; // Force metadata refresh
            } else if (ch == '\t' || ch == 27) {
                focus = 0;
            }
        } else {
            if (ch == KEY_RIGHT) {
                current_index = (current_index + 1) % music_count;
                play_file(ipc_fd, music_files[current_index]);
                wait_stream_ready(ipc_fd);
                playlist_offset = current_index < playlist_window_size ? 0 : current_index - playlist_window_size + 1;
                last_metadata_update = 0; // Force metadata refresh
            } else if (ch == KEY_LEFT) {
                current_index = (current_index - 1 + music_count) % music_count;
                play_file(ipc_fd, music_files[current_index]);
                wait_stream_ready(ipc_fd);
                playlist_offset = current_index < playlist_window_size ? 0 : current_index - playlist_window_size + 1;
                last_metadata_update = 0; // Force metadata refresh
            } else if (ch == 'L' || ch == 'l') {
                // Exit ncurses temporarily for rofi
                def_prog_mode();
                endwin();

                focus = 0;
                char *sel = select_playlist_or_radio();

                // Reinitialize ncurses
                refresh();

                if (sel) {
                    if (strcmp(sel, "Rádia") == 0) {
                        int ridx = select_radio_station();
                        if (ridx >= 0 && ridx < RADIO_COUNT) {
                            for (int i = 0; i < music_count; i++) free(music_files[i]);
                            music_count = 0;
                            for (int i = 0; i < RADIO_COUNT; i++) {
                                music_files[music_count++] = strdup(radio_urls[i]);
                            }
                            strncpy(music_folder, "Rádia", sizeof(music_folder));
                            current_index = ridx;
                            is_radio_mode = 1;
                            play_file(ipc_fd, music_files[current_index]);
                            wait_stream_ready(ipc_fd);
                            last_metadata_update = 0; // Force metadata refresh
                        }
                    } else {
                        for (int i = 0; i < music_count; i++) free(music_files[i]);
                        music_count = 0;
                        snprintf(music_folder, sizeof(music_folder), "/home/dl/Hudba/%s", sel);
                        load_music_files(music_folder);
                        current_index = 0;
                        is_radio_mode = 0;
                        play_file(ipc_fd, music_files[current_index]);
                        wait_stream_ready(ipc_fd);
                        playlist_offset = 0;
                        last_metadata_update = 0; // Force metadata refresh
                    }
                }
            } else if (ch == KEY_SRIGHT && !is_radio_mode) {
                seek_relative(ipc_fd, 60);
            } else if (ch == KEY_SLEFT && !is_radio_mode) {
                seek_relative(ipc_fd, -60);
            } else if (ch == '\t') {
                focus = 1;
                if (current_index >= playlist_offset && current_index < playlist_offset + playlist_window_size)
                    focus_idx = current_index - playlist_offset;
                else {
                    focus_idx = 0;
                    playlist_offset = current_index < playlist_window_size ? 0 : current_index - playlist_window_size + 1;
                }
            }
        }

        // Only save state every 20 frames to reduce I/O
        if (frame_counter % 20 == 0) {
            save_state(music_folder, current_index, cached_pos);
        }

        usleep(UI_REFRESH_DELAY);
    }

    endwin();
    close(ipc_fd);
    kill(pid, SIGTERM);
    for (int i = 0; i < music_count; i++)
        free(music_files[i]);
    return 0;
}

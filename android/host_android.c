/* Where SDL's activity (Game.java) starts the game: a folder to run in, a log
 * and the settings a desktop gets from its environment, then host_posix.c's
 * main. <folder>/env.txt, if it's there, sets more, a NAME=value a line, for
 * test runs. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv);

/* The guest threads share a core (RECOMP_GUEST_CPUS): the last of the fastest. */
static int fastest_cpu(void)
{
    char path[96];
    long best = 0, khz;
    int cpu, pick = 0;
    FILE *f;

    for (cpu = 0; cpu < 32; cpu++) {
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        if (!(f = fopen(path, "r")))
            continue;
        if (fscanf(f, "%ld", &khz) == 1 && khz >= best) {
            best = khz;
            pick = cpu;
        }
        fclose(f);
    }
    return pick;
}

__attribute__((visibility("default"))) int phorever_main(int argc, char **argv)
{
    char text[1024], *value, *args[] = { "phorever", NULL };
    int fd;
    FILE *f;

    if (argc < 2 || chdir(argv[1]) != 0)
        return 1;
    rename("game.log", "game-before.log");
    if ((fd = open("game.log", O_CREAT | O_TRUNC | O_WRONLY, 0644)) >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
    }
    snprintf(text, sizeof text, "%d", fastest_cpu());
    setenv("RECOMP_GUEST_CPUS", text, 1);
    snprintf(text, sizeof text, "%s/save", argv[1]);
    setenv("RECOMP_SAVE_DIR", text, 1);
    setenv("HOME", argv[1], 1);
    setenv("SDL_IOS_ORIENTATIONS", "LandscapeLeft LandscapeRight", 1);     /* Android reads it too */
    if ((f = fopen("env.txt", "r")) != NULL) {
        while (fgets(text, sizeof text, f)) {
            text[strcspn(text, "\r\n")] = 0;
            if ((value = strchr(text, '=')) != NULL) {
                *value = 0;
                setenv(text, value + 1, 1);
            }
        }
        fclose(f);
    }
    return main(1, args);
}

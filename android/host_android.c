/* Where SDL's activity (Game.java) starts the game: a folder to run in, a log
 * and the settings a desktop gets from its environment, then host_posix.c's
 * main. <folder>/env.txt, if it's there, sets more, a NAME=value a line, for
 * test runs. */
#define _GNU_SOURCE 1             /* cpu_set_t */
#include <dirent.h>
#include <fcntl.h>
#include <jni.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv);
int game_saving(void);          /* host_posix.c */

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

static int s_cores;              /* how many the app may use, in front */

__attribute__((visibility("default"))) int phoreverx_main(int argc, char **argv)
{
    char text[1024], *value, *args[] = { "phoreverx", NULL };
    cpu_set_t set;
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
    if (sched_getaffinity(0, sizeof set, &set) == 0)
        s_cores = CPU_COUNT(&set);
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

/* Android lets a process in the background run on fewer cores, and forgets which
 * ones its threads had chosen (the guest's one core, and the window's thread off
 * it): Game.java's onPause keeps them, and they are set again on return. */
static struct { pid_t tid; cpu_set_t set; } s_kept[256];
static int s_kept_count;

JNIEXPORT void JNICALL Java_org_phoreverx_Game_keepCores(JNIEnv *env, jclass cls)
{
    struct dirent *e;
    cpu_set_t own;
    DIR *d;
    int n = 0;

    (void)env;
    (void)cls;
    /* This thread chose no cores: fewer than at the start means Android has taken them
     * already (sleep does so before onPause), so keep what the last time found. */
    if (sched_getaffinity(0, sizeof own, &own) != 0 || CPU_COUNT(&own) < s_cores
            || (d = opendir("/proc/self/task")) == NULL)
        return;
    while (n < 256 && (e = readdir(d)) != NULL) {
        s_kept[n].tid = atoi(e->d_name);
        if (s_kept[n].tid > 0 && sched_getaffinity(s_kept[n].tid, sizeof s_kept[n].set, &s_kept[n].set) == 0)
            n++;
    }
    closedir(d);
    __atomic_store_n(&s_kept_count, n, __ATOMIC_RELEASE);
}

void android_cores_back(void)
{
    const int n = __atomic_load_n(&s_kept_count, __ATOMIC_ACQUIRE);
    int i;

    for (i = 0; i < n; i++)
        sched_setaffinity(s_kept[i].tid, sizeof s_kept[i].set, &s_kept[i].set);     /* fails for one that ended */
}

/* Android's file picker (frontend.cpp): Game.java copies the file from or to the
 * working folder and answers in picked(). */
extern void *SDL_AndroidGetJNIEnv(void), *SDL_AndroidGetActivity(void);     /* SDL_system.h */
static int s_picked;

void android_pick(int import, const char *name)
{
    JNIEnv *env = SDL_AndroidGetJNIEnv();
    jobject game = SDL_AndroidGetActivity();
    jclass cls = (*env)->GetObjectClass(env, game);
    jstring text = (*env)->NewStringUTF(env, name);
    jmethodID pick = (*env)->GetMethodID(env, cls, "pick", "(ZLjava/lang/String;)V");

    (*env)->CallVoidMethod(env, game, pick, (jboolean)(import != 0), text);
    (*env)->DeleteLocalRef(env, text);
    (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, game);
}

int android_picked(void)
{
    return __atomic_exchange_n(&s_picked, 0, __ATOMIC_ACQ_REL);
}

JNIEXPORT void JNICALL Java_org_phoreverx_Game_picked(JNIEnv *env, jclass cls, jint answer)
{
    (void)env;
    (void)cls;
    __atomic_store_n(&s_picked, answer, __ATOMIC_RELEASE);
}

/* Game.java's saving(). */
JNIEXPORT jboolean JNICALL Java_org_phoreverx_Game_saving(JNIEnv *env, jclass cls)
{
    (void)env;
    (void)cls;
    return game_saving() != 0;
}

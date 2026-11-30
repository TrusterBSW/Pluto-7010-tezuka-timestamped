/* Compteur d'inactivite : charge CPU reelle de la carte (top et /proc/stat sont faux ici : comptage par
 * tic de 1 ms, cale sur des flux qui travaillent eux aussi par tranches de 1 ms).
 * Un fil SCHED_IDLE par coeur compte ses tours de boucle ; il ne tourne que quand rien d'autre ne veut
 * le coeur. Charge = 1 - tours / tours_au_repos (etalonner carte au repos, sans demon).
 * Sortie : une ligne par periode : "HH:MM:SS tours_coeur0 tours_coeur1" (par seconde).
 * Usage : idlemeter [periode_s]      Compilation : arm-linux-gnueabihf-gcc -O2 -o idlemeter idlemeter.c -lpthread */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static _Atomic unsigned long cnt[2];

static void *spin(void *arg)
{
    int c = (int)(long)arg;
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(c, &cs);
    pthread_setaffinity_np(pthread_self(), sizeof cs, &cs);
    struct sched_param sp = { 0 };
    pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
    for (;;) {
        for (volatile int k = 0; k < 1000; k++)
            ;
        atomic_fetch_add_explicit(&cnt[c], 1, memory_order_relaxed);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int per = argc > 1 ? atoi(argv[1]) : 5;
    pthread_t t[2];
    for (long c = 0; c < 2; c++)
        pthread_create(&t[c], NULL, spin, (void *)c);
    struct sched_param sp = { .sched_priority = 50 };   /* the reporter must not starve */
    sched_setscheduler(0, SCHED_FIFO, &sp);
    unsigned long l0 = 0, l1 = 0;
    for (;;) {
        sleep(per);
        unsigned long a = atomic_load(&cnt[0]), b = atomic_load(&cnt[1]);
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        printf("%02d:%02d:%02d %lu %lu\n", tm.tm_hour, tm.tm_min, tm.tm_sec, (a - l0) / per, (b - l1) / per);
        fflush(stdout);
        l0 = a;
        l1 = b;
    }
}

/*
 * libo3_sysvipc.so — Cross-process SysV IPC (semget/semop/semtimedop/semctl +
 * shmget/shmat/shmdt/shmctl) LD_PRELOAD shim for Android GKI kernels compiled
 * with CONFIG_SYSVIPC=n.
 *
 * Backed by mmap'd files under /dev/shm/o3_sysvipc/ using PTHREAD_PROCESS_SHARED
 * mutex/condvar so Valve's native ARM64 Linux Steam client (steamrtarm64/steam),
 * steamwebhelper, and GE-Proton11-20-aarch64 interoperate seamlessly.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define SHIM_DIR "/dev/shm/o3_sysvipc"
#define MAX_SEMS_PER_SET 64
#define MAX_LOCAL_SLOTS 512
#define SEM_MAGIC 0x53454D31U

union semun_compat {
    int val;
    struct semid_ds *buf;
    unsigned short *array;
    struct seminfo *__buf;
};

typedef struct {
    uint32_t magic;
    uint32_t nsems;
    key_t key;
    int removed;
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    int vals[MAX_SEMS_PER_SET];
    pid_t last_pid[MAX_SEMS_PER_SET];
} sem_set_t;

typedef struct {
    int id;
    int fd;
    sem_set_t *map;
    char path[128];
} local_sem_t;

typedef struct {
    int id;
    int fd;
    size_t size;
    key_t key;
    char path[128];
    int removed;
    void *addr;
} local_shm_t;

static pthread_mutex_t g_tbl_mtx = PTHREAD_MUTEX_INITIALIZER;
static local_sem_t g_sems[MAX_LOCAL_SLOTS];
static local_shm_t g_shms[MAX_LOCAL_SLOTS];
static uint32_t g_priv_seq = 1;

static void ensure_dir(void) {
    struct stat st;
    if (stat(SHIM_DIR, &st) != 0) {
        mkdir(SHIM_DIR, 0777);
        chmod(SHIM_DIR, 0777);
    }
}

static int key_to_id(key_t key, int is_shm) {
    uint32_t h = (uint32_t)key;
    if (key == IPC_PRIVATE) {
        uint32_t seq = __sync_fetch_and_add(&g_priv_seq, 1);
        h = 0x40000000U | (((uint32_t)getpid() & 0xFFFFU) << 12) | (seq & 0xFFFU);
    }
    int id = (int)(h & 0x3FFFFFFFU);
    if (id <= 0) id = 1;
    return is_shm ? (id | 0x20000000) : id;
}

static void sem_path_for(int id, char *buf, size_t n) {
    snprintf(buf, n, "%s/sem_%08x", SHIM_DIR, (unsigned)id);
}

static void shm_path_for(int id, char *buf, size_t n) {
    snprintf(buf, n, "%s/shm_%08x", SHIM_DIR, (unsigned)id);
}

static local_sem_t *find_or_map_sem(int semid) {
    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (g_sems[i].map && g_sems[i].id == semid) return &g_sems[i];
    }
    char path[128];
    sem_path_for(semid, path, sizeof(path));
    int fd = open(path, O_RDWR);
    if (fd < 0) return NULL;
    sem_set_t *m = mmap(NULL, sizeof(sem_set_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        close(fd);
        return NULL;
    }
    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (!g_sems[i].map) {
            g_sems[i].id = semid;
            g_sems[i].fd = fd;
            g_sems[i].map = m;
            strncpy(g_sems[i].path, path, sizeof(g_sems[i].path) - 1);
            return &g_sems[i];
        }
    }
    munmap(m, sizeof(sem_set_t));
    close(fd);
    return NULL;
}

int semget(key_t key, int nsems, int semflg) {
    ensure_dir();
    if (nsems < 0 || nsems > MAX_SEMS_PER_SET) {
        errno = EINVAL;
        return -1;
    }
    int id = key_to_id(key, 0);
    char path[128];
    sem_path_for(id, path, sizeof(path));

    pthread_mutex_lock(&g_tbl_mtx);
    int flags = O_RDWR;
    int created = 0;
    int fd = -1;

    if ((semflg & IPC_CREAT) || key == IPC_PRIVATE) {
        fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0666);
        if (fd >= 0) {
            created = 1;
        } else if (errno == EEXIST) {
            if ((semflg & IPC_EXCL) && key != IPC_PRIVATE) {
                pthread_mutex_unlock(&g_tbl_mtx);
                errno = EEXIST;
                return -1;
            }
            fd = open(path, flags);
        }
    } else {
        fd = open(path, flags);
    }

    if (fd < 0) {
        pthread_mutex_unlock(&g_tbl_mtx);
        errno = ENOENT;
        return -1;
    }

    if (created) {
        fchmod(fd, 0666);
        if (ftruncate(fd, (off_t)sizeof(sem_set_t)) != 0) {
            close(fd);
            unlink(path);
            pthread_mutex_unlock(&g_tbl_mtx);
            return -1;
        }
    }

    sem_set_t *m = mmap(NULL, sizeof(sem_set_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        close(fd);
        pthread_mutex_unlock(&g_tbl_mtx);
        return -1;
    }

    if (created) {
        memset(m, 0, sizeof(*m));
        pthread_mutexattr_t ma;
        pthread_mutexattr_init(&ma);
        pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
        pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST);
        pthread_mutex_init(&m->mtx, &ma);
        pthread_mutexattr_destroy(&ma);

        pthread_condattr_t ca;
        pthread_condattr_init(&ca);
        pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
        pthread_cond_init(&m->cv, &ca);
        pthread_condattr_destroy(&ca);

        m->nsems = (nsems > 0) ? (uint32_t)nsems : 1;
        m->key = key;
        __sync_synchronize();
        m->magic = SEM_MAGIC;
    } else {
        /* Wait briefly if creator is still initializing */
        for (int tries = 0; tries < 200 && m->magic != SEM_MAGIC; tries++) {
            usleep(1000);
        }
    }

    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (g_sems[i].map && g_sems[i].id == id) {
            munmap(m, sizeof(sem_set_t));
            close(fd);
            pthread_mutex_unlock(&g_tbl_mtx);
            return id;
        }
    }
    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (!g_sems[i].map) {
            g_sems[i].id = id;
            g_sems[i].fd = fd;
            g_sems[i].map = m;
            strncpy(g_sems[i].path, path, sizeof(g_sems[i].path) - 1);
            pthread_mutex_unlock(&g_tbl_mtx);
            return id;
        }
    }
    munmap(m, sizeof(sem_set_t));
    close(fd);
    pthread_mutex_unlock(&g_tbl_mtx);
    errno = ENOSPC;
    return -1;
}

static int lock_sem_mtx(pthread_mutex_t *m) {
    int rc = pthread_mutex_lock(m);
    if (rc == EOWNERDEAD) {
        pthread_mutex_consistent(m);
        return 0;
    }
    return rc;
}

int semtimedop(int semid, struct sembuf *sops, size_t nsops, const struct timespec *timeout) {
    if (!sops || nsops == 0) return 0;

    pthread_mutex_lock(&g_tbl_mtx);
    local_sem_t *ls = find_or_map_sem(semid);
    sem_set_t *m = ls ? ls->map : NULL;
    pthread_mutex_unlock(&g_tbl_mtx);
    if (!m) {
        errno = EINVAL;
        return -1;
    }

    struct timespec deadline = {0, 0};
    if (timeout) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout->tv_sec;
        deadline.tv_nsec += timeout->tv_nsec;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    lock_sem_mtx(&m->mtx);
    while (1) {
        if (m->removed) {
            pthread_mutex_unlock(&m->mtx);
            errno = EIDRM;
            return -1;
        }
        int can_run = 1;
        int nowait = 0;
        for (size_t i = 0; i < nsops; i++) {
            if (sops[i].sem_num >= m->nsems) {
                pthread_mutex_unlock(&m->mtx);
                errno = EFBIG;
                return -1;
            }
            if (sops[i].sem_flg & IPC_NOWAIT) nowait = 1;
            int cur = m->vals[sops[i].sem_num];
            short op = sops[i].sem_op;
            if (op < 0 && cur + op < 0) { can_run = 0; break; }
            if (op == 0 && cur != 0) { can_run = 0; break; }
        }
        if (can_run) {
            pid_t pid = getpid();
            for (size_t i = 0; i < nsops; i++) {
                m->vals[sops[i].sem_num] += sops[i].sem_op;
                m->last_pid[sops[i].sem_num] = pid;
            }
            pthread_cond_broadcast(&m->cv);
            pthread_mutex_unlock(&m->mtx);
            return 0;
        }
        if (nowait) {
            pthread_mutex_unlock(&m->mtx);
            errno = EAGAIN;
            return -1;
        }
        int rc;
        if (timeout) {
            rc = pthread_cond_timedwait(&m->cv, &m->mtx, &deadline);
            if (rc == ETIMEDOUT) {
                pthread_mutex_unlock(&m->mtx);
                errno = EAGAIN;
                return -1;
            }
        } else {
            rc = pthread_cond_wait(&m->cv, &m->mtx);
        }
        if (rc == EOWNERDEAD) pthread_mutex_consistent(&m->mtx);
    }
}

int semop(int semid, struct sembuf *sops, size_t nsops) {
    return semtimedop(semid, sops, nsops, NULL);
}

int semctl(int semid, int semnum, int cmd, ...) {
    va_list ap;
    union semun_compat arg;
    memset(&arg, 0, sizeof(arg));
    if (cmd == SETVAL || cmd == GETALL || cmd == SETALL || cmd == IPC_STAT || cmd == IPC_SET || cmd == IPC_INFO || cmd == SEM_INFO) {
        va_start(ap, cmd);
        arg = va_arg(ap, union semun_compat);
        va_end(ap);
    }

    pthread_mutex_lock(&g_tbl_mtx);
    local_sem_t *ls = find_or_map_sem(semid);
    sem_set_t *m = ls ? ls->map : NULL;
    if (!m) {
        pthread_mutex_unlock(&g_tbl_mtx);
        errno = EINVAL;
        return -1;
    }

    if (cmd == IPC_RMID) {
        lock_sem_mtx(&m->mtx);
        m->removed = 1;
        pthread_cond_broadcast(&m->cv);
        pthread_mutex_unlock(&m->mtx);
        unlink(ls->path);
        munmap(ls->map, sizeof(sem_set_t));
        close(ls->fd);
        memset(ls, 0, sizeof(*ls));
        pthread_mutex_unlock(&g_tbl_mtx);
        return 0;
    }
    pthread_mutex_unlock(&g_tbl_mtx);

    lock_sem_mtx(&m->mtx);
    int ret = 0;
    switch (cmd) {
        case GETVAL:
            if (semnum < 0 || (uint32_t)semnum >= m->nsems) { errno = EINVAL; ret = -1; }
            else ret = m->vals[semnum];
            break;
        case SETVAL:
            if (semnum < 0 || (uint32_t)semnum >= m->nsems) { errno = EINVAL; ret = -1; }
            else {
                m->vals[semnum] = arg.val;
                m->last_pid[semnum] = getpid();
                pthread_cond_broadcast(&m->cv);
                ret = 0;
            }
            break;
        case GETALL:
            if (arg.array) {
                for (uint32_t i = 0; i < m->nsems; i++) arg.array[i] = (unsigned short)m->vals[i];
            }
            break;
        case SETALL:
            if (arg.array) {
                for (uint32_t i = 0; i < m->nsems; i++) m->vals[i] = arg.array[i];
                pthread_cond_broadcast(&m->cv);
            }
            break;
        case GETPID:
            ret = (semnum >= 0 && (uint32_t)semnum < m->nsems) ? m->last_pid[semnum] : getpid();
            break;
        case GETNCNT:
        case GETZCNT:
            ret = 0;
            break;
        case IPC_STAT:
            if (arg.buf) {
                memset(arg.buf, 0, sizeof(*arg.buf));
                arg.buf->sem_nsems = m->nsems;
                arg.buf->sem_perm.mode = 0666;
            }
            break;
        default:
            ret = 0;
            break;
    }
    pthread_mutex_unlock(&m->mtx);
    return ret;
}

/* ---- SysV Shared Memory (shmget / shmat / shmdt / shmctl) ---- */

int shmget(key_t key, size_t size, int shmflg) {
    ensure_dir();
    int id = key_to_id(key, 1);
    char path[128];
    shm_path_for(id, path, sizeof(path));

    pthread_mutex_lock(&g_tbl_mtx);
    int fd = -1;
    int created = 0;
    if ((shmflg & IPC_CREAT) || key == IPC_PRIVATE) {
        fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0666);
        if (fd >= 0) {
            created = 1;
        } else if (errno == EEXIST) {
            if ((shmflg & IPC_EXCL) && key != IPC_PRIVATE) {
                pthread_mutex_unlock(&g_tbl_mtx);
                errno = EEXIST;
                return -1;
            }
            fd = open(path, O_RDWR);
        }
    } else {
        fd = open(path, O_RDWR);
    }
    if (fd < 0) {
        pthread_mutex_unlock(&g_tbl_mtx);
        errno = ENOENT;
        return -1;
    }
    if (created) {
        fchmod(fd, 0666);
        size_t sz = size ? size : 4096;
        if (ftruncate(fd, (off_t)sz) != 0) {
            close(fd);
            unlink(path);
            pthread_mutex_unlock(&g_tbl_mtx);
            return -1;
        }
    }
    struct stat st;
    fstat(fd, &st);

    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (g_shms[i].fd > 0 && g_shms[i].id == id) {
            close(fd);
            pthread_mutex_unlock(&g_tbl_mtx);
            return id;
        }
    }
    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (g_shms[i].fd <= 0) {
            g_shms[i].id = id;
            g_shms[i].fd = fd;
            g_shms[i].size = (size_t)st.st_size;
            g_shms[i].key = key;
            strncpy(g_shms[i].path, path, sizeof(g_shms[i].path) - 1);
            pthread_mutex_unlock(&g_tbl_mtx);
            return id;
        }
    }
    close(fd);
    pthread_mutex_unlock(&g_tbl_mtx);
    errno = ENOSPC;
    return -1;
}

void *shmat(int shmid, const void *shmaddr, int shmflg) {
    pthread_mutex_lock(&g_tbl_mtx);
    local_shm_t *ls = NULL;
    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (g_shms[i].fd > 0 && g_shms[i].id == shmid) { ls = &g_shms[i]; break; }
    }
    if (!ls) {
        char path[128];
        shm_path_for(shmid, path, sizeof(path));
        int fd = open(path, O_RDWR);
        if (fd < 0) {
            pthread_mutex_unlock(&g_tbl_mtx);
            errno = EINVAL;
            return (void *)-1;
        }
        struct stat st;
        fstat(fd, &st);
        for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
            if (g_shms[i].fd <= 0) {
                ls = &g_shms[i];
                ls->id = shmid;
                ls->fd = fd;
                ls->size = (size_t)st.st_size;
                strncpy(ls->path, path, sizeof(ls->path) - 1);
                break;
            }
        }
        if (!ls) {
            close(fd);
            pthread_mutex_unlock(&g_tbl_mtx);
            errno = ENOMEM;
            return (void *)-1;
        }
    }
    int prot = (shmflg & SHM_RDONLY) ? PROT_READ : (PROT_READ | PROT_WRITE);
    void *p = mmap((void *)shmaddr, ls->size ? ls->size : 4096, prot, MAP_SHARED, ls->fd, 0);
    if (p == MAP_FAILED) {
        pthread_mutex_unlock(&g_tbl_mtx);
        return (void *)-1;
    }
    ls->addr = p;
    pthread_mutex_unlock(&g_tbl_mtx);
    return p;
}

int shmdt(const void *shmaddr) {
    pthread_mutex_lock(&g_tbl_mtx);
    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (g_shms[i].addr == shmaddr && shmaddr != NULL) {
            munmap((void *)shmaddr, g_shms[i].size ? g_shms[i].size : 4096);
            g_shms[i].addr = NULL;
            if (g_shms[i].removed) {
                close(g_shms[i].fd);
                memset(&g_shms[i], 0, sizeof(g_shms[i]));
            }
            pthread_mutex_unlock(&g_tbl_mtx);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_tbl_mtx);
    return 0;
}

int shmctl(int shmid, int cmd, struct shmid_ds *buf) {
    pthread_mutex_lock(&g_tbl_mtx);
    local_shm_t *ls = NULL;
    for (int i = 0; i < MAX_LOCAL_SLOTS; i++) {
        if (g_shms[i].fd > 0 && g_shms[i].id == shmid) { ls = &g_shms[i]; break; }
    }
    if (!ls) {
        char path[128];
        shm_path_for(shmid, path, sizeof(path));
        if (cmd == IPC_RMID) {
            unlink(path);
            pthread_mutex_unlock(&g_tbl_mtx);
            return 0;
        }
        pthread_mutex_unlock(&g_tbl_mtx);
        errno = EINVAL;
        return -1;
    }
    if (cmd == IPC_RMID) {
        unlink(ls->path);
        ls->removed = 1;
        if (!ls->addr) {
            close(ls->fd);
            memset(ls, 0, sizeof(*ls));
        }
    } else if (cmd == IPC_STAT && buf) {
        memset(buf, 0, sizeof(*buf));
        buf->shm_segsz = ls->size;
        buf->shm_perm.mode = 0666;
        buf->shm_nattch = ls->addr ? 1 : 0;
    }
    pthread_mutex_unlock(&g_tbl_mtx);
    return 0;
}

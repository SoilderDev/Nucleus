// System V IPC: shared memory, semaphores and message queues
#include "check.h"
#include <fcntl.h>
#include <sched.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/syscall.h>

#define PAGE 4096

static int sem_op(int id, int num, int op, int flags) {
    struct sembuf b = { num, op, flags };
    return semop(id, &b, 1);
}

static char* read_file(const char* path) {
    static char buf[65536];
    int fd = open(path, O_RDONLY), n = 0, r;
    while (fd >= 0 && (r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0) n += r;
    if (fd >= 0) close(fd);
    buf[n] = 0;
    return buf;
}

static void test_shm(void) {
    struct shmid_ds ds;
    int status;
    key_t key = 0x4E000000 | getpid();
    FAILS(shmget(key, PAGE, 0600), ENOENT);
    int id = shmget(key, 5000, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(id >= 0 && shmget(key, 0, 0) == id && shmget(key, 5000, IPC_CREAT | 0600) == id);
    FAILS(shmget(key, PAGE, IPC_CREAT | IPC_EXCL), EEXIST);
    FAILS(shmget(key, 5001, 0), EINVAL);
    FAILS(shmget(IPC_PRIVATE, 0, 0600), EINVAL);

    char* a = shmat(id, NULL, 0);
    char* b = shmat(id, NULL, SHM_RDONLY);
    CHECK(a != (void*)-1 && b != (void*)-1 && a != b);
    CHECK(!a[0] && !a[4999]);
    strcpy(a + PAGE, "hello");
    CHECK(!strcmp(b + PAGE, "hello"));
    CHECK(!shmctl(id, IPC_STAT, &ds) && ds.shm_nattch == 2 && ds.shm_segsz == 5000 && ds.shm_cpid == getpid());
    CHECK(ds.shm_perm.__key == key && (ds.shm_perm.mode & 0777) == 0600 && ds.shm_atime && ds.shm_ctime);
    CHECK(KILLED(CHILD({ b[0] = 1; }), SIGSEGV));

    // A child has it, too
    status = CHILD({
        struct shmid_ds d;
        CHECK(!shmctl(id, IPC_STAT, &d) && d.shm_nattch == 4);
        strcpy(a, "child");
        CHECK(!shmdt(b) && !shmctl(id, IPC_STAT, &d) && d.shm_nattch == 3);
    });
    CHECK(EXITED(status, 0) && !strcmp(b, "child"));
    CHECK(!shmctl(id, IPC_STAT, &ds) && ds.shm_nattch == 2);

    // In pieces, and at a place of our choice
    CHECK(!mprotect(a, PAGE, PROT_READ) && !shmdt(a));
    FAILS(shmdt(a), EINVAL);
    CHECK(shmat(id, a, 0) == a && a[0] == 'c');
    CHECK(shmat(id, a, 0) == (void*)-1 && errno == EINVAL);
    CHECK(shmat(id, a + 1, 0) == (void*)-1 && errno == EINVAL);
    CHECK(shmat(id, a + 1, SHM_RND | SHM_REMAP) == a);

    // Removed, but it works on until the last one has left it
    CHECK(!shmctl(id, IPC_RMID, NULL));
    FAILS(shmget(key, 0, 0), ENOENT);
    CHECK(!shmctl(id, IPC_STAT, &ds) && (ds.shm_perm.mode & SHM_DEST) && ds.shm_nattch == 2);
    char* c = shmat(id, NULL, 0);
    CHECK(c != (void*)-1 && !strcmp(c, "child"));
    CHECK(!shmdt(a) && !shmdt(b) && !strcmp(c, "child") && !shmdt(c));
    FAILS(shmctl(id, IPC_STAT, &ds), EINVAL);

    // Gone with the process
    id = shmget(IPC_PRIVATE, PAGE, 0600);
    status = CHILD({ CHECK(shmat(id, NULL, 0) != (void*)-1 && !shmctl(id, IPC_RMID, NULL)); });
    CHECK(EXITED(status, 0));
    FAILS(shmctl(id, IPC_STAT, &ds), EINVAL);
}

static void test_sem(void) {
    struct semid_ds ds;
    unsigned short values[3] = { 1, 2, 3 };
    int id = semget(IPC_PRIVATE, 3, 0600);
    CHECK(id >= 0 && !semctl(id, 0, SETALL, values));
    values[0] = values[2] = 9;
    CHECK(!semctl(id, 0, GETALL, values) && values[0] == 1 && values[2] == 3);
    CHECK(!semctl(id, 1, SETVAL, 5) && semctl(id, 1, GETVAL) == 5 && semctl(id, 1, GETPID) == getpid());
    FAILS(semctl(id, 3, GETVAL), EINVAL);
    FAILS(semctl(id, 0, SETVAL, 40000), ERANGE);
    CHECK(!semctl(id, 0, IPC_STAT, &ds) && ds.sem_nsems == 3 && !ds.sem_otime);

    // All or nothing
    struct sembuf ops[2] = { { 0, -1, 0 }, { 2, -4, IPC_NOWAIT } };
    FAILS(semop(id, ops, 2), EAGAIN);
    CHECK(semctl(id, 0, GETVAL) == 1 && semctl(id, 2, GETVAL) == 3);
    ops[1].sem_op = -3;
    CHECK(!semop(id, ops, 2) && semctl(id, 0, GETVAL) == 0 && semctl(id, 2, GETVAL) == 0);
    CHECK(!sem_op(id, 0, 0, 0));
    FAILS(sem_op(id, 3, 1, 0), EFBIG);
    FAILS(semop(id, ops, 0), EINVAL);

    // Waiting, for more and for zero
    int pid = fork();
    if (!pid) _exit(sem_op(id, 0, -2, 0) ? 1 : 0);
    while (semctl(id, 0, GETNCNT) != 1) sleep_ms(1);
    int other = fork();
    if (!other) _exit(sem_op(id, 1, 0, 0) ? 1 : 0);
    while (semctl(id, 1, GETZCNT) != 1) sleep_ms(1);
    int status;
    CHECK(!sem_op(id, 0, 1, 0) && waitpid(pid, &status, WNOHANG) == 0);
    CHECK(!sem_op(id, 0, 1, 0) && waitpid(pid, &status, 0) == pid && EXITED(status, 0));
    CHECK(!semctl(id, 1, SETVAL, 0) && waitpid(other, &status, 0) == other && EXITED(status, 0));
    CHECK(!semctl(id, 0, GETNCNT) && !semctl(id, 1, GETZCNT));

    struct sembuf down = { 0, -1, 0 };
    struct timespec t = { 0, 20000000 };
    FAILS(semtimedop(id, &down, 1, &t), EAGAIN);

    // A signal ends it, even if other calls would go on
    struct sigaction action = { .sa_handler = handler, .sa_flags = SA_RESTART };
    sigaction(SIGALRM, &action, NULL);
    ualarm(20000, 0);
    FAILS(sem_op(id, 0, -1, 0), EINTR);

    // What a process has taken comes back when it dies
    CHECK(!semctl(id, 0, SETVAL, 3));
    status = CHILD({ CHECK(!sem_op(id, 0, -2, SEM_UNDO) && !sem_op(id, 1, 1, SEM_UNDO) && semctl(id, 0, GETVAL) == 1); });
    CHECK(EXITED(status, 0) && semctl(id, 0, GETVAL) == 3 && semctl(id, 1, GETVAL) == 0);

    pid = fork();
    if (!pid) { sem_op(id, 1, -1, 0); _exit(errno == EIDRM ? 0 : 1); }
    while (semctl(id, 1, GETNCNT) != 1) sleep_ms(1);
    CHECK(!semctl(id, 0, IPC_RMID));
    CHECK(waitpid(pid, &status, 0) == pid && EXITED(status, 0));
    FAILS(semctl(id, 0, GETVAL), EINVAL);
}

struct text { long type; char text[64]; };

static void test_msg(void) {
    struct msqid_ds ds;
    struct text m = { 3, "three" };
    int status;
    int id = msgget(IPC_PRIVATE, 0600);
    CHECK(id >= 0 && !msgsnd(id, &m, 6, 0));
    m = (struct text) { 1, "one" };
    CHECK(!msgsnd(id, &m, 4, 0));
    m = (struct text) { 2, "two" };
    CHECK(!msgsnd(id, &m, 4, 0));
    CHECK(!msgctl(id, IPC_STAT, &ds) && ds.msg_qnum == 3 && ds.msg_cbytes == 14 && ds.msg_lspid == getpid());
    FAILS(msgrcv(id, &m, 2, 2, 0), E2BIG);
    CHECK(msgrcv(id, &m, 64, 2, 0) == 4 && !strcmp(m.text, "two") && m.type == 2);
    CHECK(msgrcv(id, &m, 64, -3, 0) == 4 && !strcmp(m.text, "one"));
    CHECK(msgrcv(id, &m, 2, 0, MSG_NOERROR) == 2 && m.type == 3);
    FAILS(msgrcv(id, &m, 64, 0, IPC_NOWAIT), ENOMSG);
    m.type = 0;
    FAILS(msgsnd(id, &m, 1, 0), EINVAL);

    // Until it is full, and with somebody on the other side
    char big[sizeof(long) + 8192];
    *(long*)big = 7;
    CHECK(!msgsnd(id, big, 8192, 0) && !msgsnd(id, big, 8192, 0));
    FAILS(msgsnd(id, big, 1, IPC_NOWAIT), EAGAIN);
    int pid = fork();
    if (!pid) { sleep_ms(20); _exit(msgrcv(id, big, 8192, 0, 0) == 8192 ? 0 : 1); }
    CHECK(!msgsnd(id, big, 100, 0) && waitpid(pid, &status, 0) == pid && EXITED(status, 0));
    CHECK(!msgctl(id, IPC_RMID, NULL));
    FAILS(msgsnd(id, big, 1, 0), EINVAL);
}

static void test_namespace(void) {
    int id = shmget(IPC_PRIVATE, PAGE, 0666);
    int status = CHILD({
        struct shmid_ds d;
        CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWIPC));
        FAILS(shmctl(id, IPC_STAT, &d), EINVAL);
        int inside = shmget(1234, PAGE, IPC_CREAT | 0600);
        CHECK(inside >= 0 && shmat(inside, NULL, 0) != (void*)-1);
        int sem = semget(1234, 1, IPC_CREAT | 0600);
        CHECK(!sem_op(sem, 0, 1, SEM_UNDO));
        CHECK(strstr(read_file("/proc/sysvipc/shm"), "1234 "));
    });
    CHECK(EXITED(status, 0));
    FAILS(shmget(1234, 0, 0), ENOENT);
    CHECK(!shmctl(id, IPC_RMID, NULL));
}

static const struct test tests[] = {
    { "shm", test_shm }, { "sem", test_sem }, { "msg", test_msg }, { "namespace", test_namespace },
};

int main(int argc, char** argv) {
    return run_tests(tests, sizeof(tests) / sizeof(*tests), argc, argv);
}

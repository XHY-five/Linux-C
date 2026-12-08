#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/wait.h>

/*
 * ============================================================================
 * sw_master: 交换机多进程主控守护管理器 (Linux 多进程生命周期与信号管理核心实战)
 *
 * [Linux 系统编程笔试高频考点全覆盖]
 * 1. fork() + execv() 创建并加载异构子进程 (sw_dataplane 与 sw_ctrlplane)；
 * 2. SIGCHLD + waitpid(-1, &status, WNOHANG) 循环非阻塞回收子进程，彻底杜绝僵尸进程 (Zombie)！
 * 3. WIFSIGNALED / WTERMSIG 检测子进程段错误等异常崩溃并自动重启自愈 (High Availability)；
 * 4. SIGINT / SIGTERM 信号转发给所有子进程并等待优雅退出，防止产生孤儿进程 (Orphan)！
 * ============================================================================
 */

static volatile sig_atomic_t g_master_stop = 0;

static void on_stop_signal(int sig)
{
    (void)sig;
    g_master_stop = 1;
}

static pid_t spawn_process(const char *bin_path, char *const child_argv[])
{
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }
    if (pid == 0) {
        /* 子进程：恢复默认信号处理，加载目标可执行程序映像 */
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        execv(bin_path, child_argv);
        /* 只有 execv 失败时才会执行到这里（必须用 _exit 避免刷新父进程继承的标准 I/O 缓冲区！） */
        perror("execv");
        _exit(127);
    }
    return pid;
}

int main(int argc, char *argv[])
{
    if (argc < 3) {
        fprintf(stderr, "用法: sudo %s [-q] <port1> <port2> [port3 ...]\n", argv[0]);
        fprintf(stderr, "示例: sudo ip netns exec sw %s swp1 swp2 swp3\n", argv[0]);
        return EXIT_FAILURE;
    }

    /* 解析自身可执行文件所在目录，自动定位同目录下的 sw_dataplane 和 sw_ctrlplane */
    char self_path[PATH_MAX];
    ssize_t rlen = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (rlen < 0) {
        perror("readlink(/proc/self/exe)");
        return EXIT_FAILURE;
    }
    self_path[rlen] = '\0';
    char *bin_dir = dirname(self_path);

    char dp_bin[PATH_MAX], ctrl_bin[PATH_MAX];
    snprintf(dp_bin, sizeof(dp_bin), "%s/sw_dataplane", bin_dir);
    snprintf(ctrl_bin, sizeof(ctrl_bin), "%s/sw_ctrlplane", bin_dir);

    /* 构造 sw_dataplane 的参数列表 */
    char **dp_argv = calloc((size_t)argc + 1, sizeof(char *));
    if (!dp_argv) {
        return EXIT_FAILURE;
    }
    dp_argv[0] = dp_bin;
    for (int i = 1; i < argc; i++) {
        dp_argv[i] = argv[i];
    }
    dp_argv[argc] = NULL;

    char *ctrl_argv[] = { ctrl_bin, NULL };

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    printf("[sw_master] 启动交换机子进程组 (master pid=%d)...\n", getpid());
    pid_t dp_pid = spawn_process(dp_bin, dp_argv);
    usleep(200000); /* 等待 200ms 让转发面先建好共享内存与 IPC Socket */
    pid_t ctrl_pid = spawn_process(ctrl_bin, ctrl_argv);

    if (dp_pid < 0 || ctrl_pid < 0) {
        g_master_stop = 1;
    }

    /* 主监控循环：非阻塞巡检子进程退出状态，异常崩溃时自动拉起 */
    while (!g_master_stop) {
        int status = 0;
        pid_t dead = waitpid(-1, &status, WNOHANG);
        if (dead > 0) {
            if (WIFSIGNALED(status)) {
                printf("[sw_master] 警告: 子进程 pid=%d 被信号 %d 异常终止！1 秒后自动重启...\n",
                       dead, WTERMSIG(status));
            } else if (WIFEXITED(status)) {
                printf("[sw_master] 警告: 子进程 pid=%d 退出 (code=%d)！1 秒后自动重启...\n",
                       dead, WEXITSTATUS(status));
            }
            fflush(stdout);

            if (!g_master_stop) {
                sleep(1);
                if (dead == dp_pid) {
                    dp_pid = spawn_process(dp_bin, dp_argv);
                } else if (dead == ctrl_pid) {
                    ctrl_pid = spawn_process(ctrl_bin, ctrl_argv);
                }
            }
        } else {
            usleep(200000);
        }
    }

    /* 优雅停机：先停控制面，再停转发面，并调用阻塞 waitpid 回收所有子进程避免僵尸残留 */
    printf("\n[sw_master] 正在有序停止交换机所有子进程...\n");
    if (ctrl_pid > 0) {
        kill(ctrl_pid, SIGTERM);
        waitpid(ctrl_pid, NULL, 0);
    }
    if (dp_pid > 0) {
        kill(dp_pid, SIGTERM);
        waitpid(dp_pid, NULL, 0);
    }

    free(dp_argv);
    printf("[sw_master] 全系统已安全关闭。\n");
    return EXIT_SUCCESS;
}

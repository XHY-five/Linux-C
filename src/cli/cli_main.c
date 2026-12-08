#include "common/ipc_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

static void print_usage(const char *prog)
{
    printf("MiniSwitch-C 命令行配置与诊断工具 (北向 CLI -> 控制面 SAI -> 转发面)\n\n");
    printf("用法:\n");
    printf("  %s show <port|vlan|mac|intf|arp|route>           查看交换机实时转发表与统计\n", prog);
    printf("  %s vlan <add|del> <vid>                          创建或删除 VLAN (1..4094)\n", prog);
    printf("  %s port set <port> access <pvid>                 配置端口为 Access 模式\n", prog);
    printf("  %s port set <port> trunk <native_vid> <v1,v2..>  配置端口为 Trunk 模式\n", prog);
    printf("  %s fdb add <vid> <mac> <port>                    添加静态单播 MAC 表项\n", prog);
    printf("  %s fdb flush                                     清空所有动态学习的 MAC 表项\n", prog);
    printf("  %s intf add <vid> <ip/prefix_len>                配置三层 SVI 网关 (如 192.168.10.254/24)\n", prog);
    printf("  %s intf del <vid>                                删除三层 SVI 网关接口\n", prog);
    printf("  %s route add <prefix/len> <nexthop_ip>           添加 IPv4 静态路由\n", prog);
    printf("  %s route del <prefix/len>                        删除 IPv4 静态路由\n", prog);
}

int main(int argc, char *argv[])
{
    if (argc < 2 || strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0) {
        print_usage(argv[0]);
        return EXIT_SUCCESS;
    }

    char cmdline[512] = "";
    size_t off = 0;
    for (int i = 1; i < argc; i++) {
        int n = snprintf(cmdline + off, sizeof(cmdline) - off, "%s%s",
                         (i > 1) ? " " : "", argv[i]);
        if (n > 0) {
            off += (size_t)n;
        }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket(AF_UNIX)");
        return EXIT_FAILURE;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", SW_CTRL_CLI_SOCK_PATH);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "连接控制面 (%s) 失败: 请确认 sw_ctrlplane 已运行。\n", SW_CTRL_CLI_SOCK_PATH);
        close(fd);
        return EXIT_FAILURE;
    }

    if (send(fd, cmdline, strlen(cmdline), 0) < 0) {
        perror("send");
        close(fd);
        return EXIT_FAILURE;
    }

    char resp[8192];
    ssize_t n;
    int exit_code = EXIT_SUCCESS;
    while ((n = recv(fd, resp, sizeof(resp) - 1, 0)) > 0) {
        resp[n] = '\0';
        fputs(resp, stdout);
        if (strncmp(resp, "ERROR:", 6) == 0) {
            exit_code = EXIT_FAILURE;
        }
    }

    close(fd);
    return exit_code;
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>       // 多线程必备
#include <sys/socket.h>
#include <sys/time.h>      // 计算耗时的神器
#include <netinet/in.h>
#include <arpa/inet.h>

#include "proto.h"

#define SERVER_IP "127.0.0.1"
#define PORT      8888

// 每个压测线程的专属上下文
typedef struct
{
    int      id;           // 线程编号
    int      sock;         // 专属套接字
    int      req_count;    // 这个线程要发多少个请求
    int      ok;           // 成功次数
    int      fail;         // 失败次数
    // 🔥 重点：每个线程必须有自己独立的接收缓冲区！
    // 如果像 client.c 那样用 static 共享缓冲区，多线程并发时会互相覆盖，直接串台崩溃。
    uint8_t  buf[4096];
    int      buf_len;
} WorkerCtx;

// 收包函数：带专属缓冲区的粘包处理
static int recv_frame(WorkerCtx *w, uint8_t *type, char *json, int *json_len)
{
    while (1)
    {
        int res = proto_unpack(w->buf, w->buf_len, type, (uint8_t *)json, json_len);
        if (res > 0)
        {
            // 成功拆出一帧，把用掉的字节移走
            memmove(w->buf, w->buf + res, w->buf_len - res);
            w->buf_len -= res;
            return res;
        }
        if (res == -2) { w->buf_len = 0; } // 坏包重同步

        // 阻塞读取网络数据
        int n = recv(w->sock, w->buf + w->buf_len, (int)sizeof(w->buf) - w->buf_len, 0);
        if (n <= 0) return -1;
        w->buf_len += n;
    }
}

// 发送请求函数
static void send_cmd(int sock, uint8_t type, const char *json)
{
    uint8_t frame[MAX_FRAME];
    int total = proto_pack(type, json, frame);
    if (total > 0) send(sock, frame, total, 0);
}

// 🌟 打工仔线程：专门负责拼命发请求
static void *worker(void *arg)
{
    WorkerCtx *w = (WorkerCtx *)arg;
    for (int i = 0; i < w->req_count; i++)
    {
        uint8_t type;
        char json[MAX_PAYLOAD + 1];
        int json_len;

        // 交替发 latest / history，模拟真实混合负载
        if (i % 2 == 0)
            send_cmd(w->sock, TYPE_QUERY_LATEST, "{}");
        else
            send_cmd(w->sock, TYPE_QUERY_HISTORY, "{\"limit\":10}");

        // 发送后立即阻塞等待响应，收到才算成功
        if (recv_frame(w, &type, json, &json_len) > 0)
            w->ok++;
        else
            w->fail++;
    }
    return NULL;
}

int main(int argc, char *argv[])
{
    // 解析命令行参数，默认 100 连接，每个 100 请求
    int conns = argc > 1 ? atoi(argv[1]) : 100;
    int reqs  = argc > 2 ? atoi(argv[2]) : 100;
    if (conns <= 0) conns = 100;
    if (reqs  <= 0) reqs  = 100;

    // calloc 申请内存并自动清零，为每个连接和线程分配空间
    WorkerCtx *w = (WorkerCtx *)calloc(conns, sizeof(WorkerCtx));
    pthread_t *t = (pthread_t *)calloc(conns, sizeof(pthread_t));
    if (!w || !t) { fprintf(stderr, "内存不足\n"); return -1; }

    // 记录开始时间
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    // 1. 疯狂建立连接
    for (int i = 0; i < conns; i++)
    {
        w[i].id = i;
        w[i].req_count = reqs;
        w[i].sock = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(PORT);
        inet_pton(AF_INET, SERVER_IP, &addr.sin_addr);
        
        if (connect(w[i].sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
        {
            perror("connect");
            w[i].sock = -1;
        }
    }

    // 2. 起线程，每个连接配一个专属线程去发请求
    for (int i = 0; i < conns; i++)
        if (w[i].sock >= 0)
            pthread_create(&t[i], NULL, worker, &w[i]);

    // 3. 主线程等待所有打工仔把活干完
    for (int i = 0; i < conns; i++)
        if (w[i].sock >= 0)
            pthread_join(t[i], NULL);

    // 记录结束时间，计算耗时
    gettimeofday(&t1, NULL);
    double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_usec - t0.tv_usec) / 1e6;

    // 汇总统计结果
    int ok = 0, fail = 0;
    for (int i = 0; i < conns; i++) { ok += w[i].ok; fail += w[i].fail; }

    // 打印华丽成绩单
    printf("\n===== 压测结果 =====\n");
    printf("连接数: %d，每连接请求数: %d\n", conns, reqs);
    printf("成功: %d，失败: %d\n", ok, fail);
    if (elapsed > 0)
        printf("总耗时: %.3f 秒，吞吐: %.0f req/s\n", elapsed, (ok + fail) / elapsed);

    // 释放资源
    for (int i = 0; i < conns; i++)
        if (w[i].sock >= 0) close(w[i].sock);
    free(w);
    free(t);
    return 0;
}
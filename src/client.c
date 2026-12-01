#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "proto.h"
#include "cJSON.h"

#define SERVER_IP "127.0.0.1"
#define PORT 8888

// 心跳间隔必须远小于服务端的超时（10s），否则自己会被回收
#define HEARTBEAT_INTERVAL_SEC 3

static int sock;

// ================= 收包线程 =================
// 服务端会「主动」推告警/事件/订阅数据，而客户端又是「发一条等一条」的同步模型。
// 如果还用单线程阻塞收包，主动推送会插在请求和响应之间，导致响应错位。
// 所以单独开一个收包线程：响应帧交给主线程，广播帧直接打印。

static volatile int g_running = 1;   // 退出标志（收包/心跳线程都看它）

// 主线程和收包线程之间的「响应交接箱」
static pthread_mutex_t g_resp_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_resp_cond = PTHREAD_COND_INITIALIZER;
static uint8_t g_resp_type;
static char    g_resp_json[MAX_PAYLOAD + 1];
static int     g_resp_ready = 0;   // 1 = 有一帧响应等主线程取走
static int     g_conn_lost  = 0;   // 1 = 连接断开

// 发送锁：主线程发请求、心跳线程发心跳，两个线程可能同时写 socket
static pthread_mutex_t g_send_lock = PTHREAD_MUTEX_INITIALIZER;

// 发一个请求帧（加锁：主线程发请求、心跳线程发心跳可能同时写 socket）
static void send_cmd_safe(uint8_t type, const char *json_str)
{
    uint8_t frame[MAX_FRAME];
    int total_len = proto_pack(type, json_str, frame);
    if (total_len <= 0) return;

    pthread_mutex_lock(&g_send_lock);
    send(sock, frame, total_len, 0);
    pthread_mutex_unlock(&g_send_lock);
}

// 阻塞地等待一个完整帧，拆出 type 和 json payload（自带缓冲区，自动处理粘包/半包）
static int recv_frame(uint8_t *type, char *json_payload, int *json_len)
{
    static uint8_t buf[4096];
    static int buf_len = 0;

    while (1)
    {
        int res = proto_unpack(buf, buf_len, type, (uint8_t *)json_payload, json_len);
        if (res > 0)
        {
            memmove(buf, buf + res, buf_len - res);
            buf_len -= res;
            return res;
        }
        if (res == -2) { buf_len = 0; }

        int n = recv(sock, buf + buf_len, (int)sizeof(buf) - buf_len, 0);
        if (n <= 0) return -1;
        buf_len += n;
    }
}

// 收包线程：循环收帧并按类型分发
static void *recv_thread_fn(void *arg)
{
    (void)arg;
    uint8_t type;
    char json[MAX_PAYLOAD + 1];
    int json_len;

    while (g_running)
    {
        if (recv_frame(&type, json, &json_len) <= 0)
        {
            // 连接断开：通知主线程别再等了
            pthread_mutex_lock(&g_resp_lock);
            g_conn_lost = 1;
            pthread_cond_broadcast(&g_resp_cond);
            pthread_mutex_unlock(&g_resp_lock);
            break;
        }

        if (type == TYPE_QUERY_LATEST || type == TYPE_QUERY_HISTORY ||
            type == TYPE_CONTROL      || type == TYPE_SET_THRESHOLD ||
            type == TYPE_HEARTBEAT)
        {
            // 这些是「对某条请求的响应」：交给主线程
            pthread_mutex_lock(&g_resp_lock);
            g_resp_type = type;
            strncpy(g_resp_json, json, sizeof(g_resp_json) - 1);
            g_resp_json[sizeof(g_resp_json) - 1] = '\0';
            g_resp_ready = 1;
            pthread_cond_signal(&g_resp_cond);
            pthread_mutex_unlock(&g_resp_lock);
        }
        else if (type == TYPE_ALARM)
        {
            printf("\n🚨 [告警] %s\n> ", json);
            fflush(stdout);
        }
        else if (type == TYPE_EVENT)
        {
            printf("\n👋 [事件] %s\n> ", json);
            fflush(stdout);
        }
        else if (type == TYPE_SENSOR_DATA)
        {
            printf("\n📡 [推送] %s\n> ", json);
            fflush(stdout);
        }
        else
        {
            printf("\n❓ [未知帧 type=%d] %s\n> ", type, json);
            fflush(stdout);
        }
    }
    return NULL;
}

// 心跳线程：每 HEARTBEAT_INTERVAL_SEC 发一帧心跳，证明自己还活着
static void sleep_interruptible(int seconds)
{
    for (int i = 0; i < seconds * 10; i++)
    {
        if (!g_running) return;
        usleep(100000);   // 100ms 一小段，退出时能尽快醒来
    }
}

static void *heartbeat_thread_fn(void *arg)
{
    (void)arg;
    while (g_running)
    {
        sleep_interruptible(HEARTBEAT_INTERVAL_SEC);
        if (!g_running) break;
        send_cmd_safe(TYPE_HEARTBEAT, "{\"beat\":1}");
    }
    return NULL;
}

// 主线程阻塞等待一帧「响应」（广播帧由收包线程直接打印，不会进这里）
static int wait_response(uint8_t *type, char *json)
{
    pthread_mutex_lock(&g_resp_lock);
    while (!g_resp_ready && !g_conn_lost && g_running)
        pthread_cond_wait(&g_resp_cond, &g_resp_lock);

    if (g_conn_lost || !g_resp_ready)
    {
        pthread_mutex_unlock(&g_resp_lock);
        return -1;
    }
    *type = g_resp_type;
    strcpy(json, g_resp_json);
    g_resp_ready = 0;
    pthread_mutex_unlock(&g_resp_lock);
    return 0;
}

int main()
{
    sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(PORT);
    inet_pton(AF_INET, SERVER_IP, &serv_addr.sin_addr);

    if (connect(sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0)
    {
        perror("连接网关失败");
        return -1;
    }

    // 起收包线程 + 心跳线程
    pthread_t recv_tid, hb_tid;
    pthread_create(&recv_tid, NULL, recv_thread_fn, NULL);
    pthread_create(&hb_tid, NULL, heartbeat_thread_fn, NULL);

    printf("====================================\n");
    printf("    🎙️ 欢迎使用 AI 智能网关控制台\n");
    printf("====================================\n");
    printf("请用指令控制你的家电：\n");
    printf("  latest       查最新一条\n");
    printf("  history [N]  查最近 N 条\n");
    printf("  subscribe    订阅周期推送\n");
    printf("  unsubscribe  取消订阅\n");
    printf("  control <设备> <on|off>  控制继电器/LED\n");
    printf("  threshold <temp> <hum>   设置告警阈值\n");
    printf("  open_<设备> / close_<设备>  小爱同学风格开关\n");
    printf("  exit         退出\n");

    char input[256];
    uint8_t type;
    char json[MAX_PAYLOAD + 1];

    while (g_running)
    {
        printf("\n> ");
        fflush(stdout);
        if (fgets(input, sizeof(input), stdin) == NULL) break;
        input[strcspn(input, "\r\n")] = '\0';
        if (input[0] == '\0') continue;

        if (strcmp(input, "exit") == 0) break;

        // 小爱同学风格：open_<设备> -> control <设备> on
        if (strncmp(input, "open_", 5) == 0)
        {
            char device[64];
            strncpy(device, input + 5, sizeof(device) - 1);
            device[sizeof(device) - 1] = '\0';
            snprintf(input, sizeof(input), "control %s on", device);
        }
        else if (strncmp(input, "close_", 6) == 0)
        {
            char device[64];
            strncpy(device, input + 6, sizeof(device) - 1);
            device[sizeof(device) - 1] = '\0';
            snprintf(input, sizeof(input), "control %s off", device);
        }

        if (strcmp(input, "latest") == 0)
        {
            send_cmd_safe(TYPE_QUERY_LATEST, "{}");
            if (wait_response(&type, json) == 0)
                printf("📥 最新数据：\n%s\n", json);
            else
                printf("❌ 接收响应失败（连接可能已断开）\n");
        }
        else if (strncmp(input, "history", 7) == 0)
        {
            int limit = 5;
            sscanf(input, "history %d", &limit);
            if (limit <= 0) limit = 5;

            cJSON *root = cJSON_CreateObject();
            cJSON_AddNumberToObject(root, "limit", limit);
            char *json_str = cJSON_PrintUnformatted(root);
            send_cmd_safe(TYPE_QUERY_HISTORY, json_str);
            cJSON_free(json_str);
            cJSON_Delete(root);

            if (wait_response(&type, json) == 0)
                printf("📥 历史数据：\n%s\n", json);
            else
                printf("❌ 接收响应失败\n");
        }
        else if (strcmp(input, "subscribe") == 0)
        {
            send_cmd_safe(TYPE_SUBSCRIBE, "{}");
            if (wait_response(&type, json) == 0)
                printf("✅ 订阅成功，推送数据会实时显示；输入 unsubscribe 取消订阅\n");
            else
                printf("❌ 订阅失败\n");
        }
        else if (strcmp(input, "unsubscribe") == 0)
        {
            send_cmd_safe(TYPE_SUBSCRIBE_STOP, "{}");
            if (wait_response(&type, json) == 0)
                printf("✅ 已取消订阅\n");
            else
                printf("❌ 取消失败\n");
        }
        else if (strncmp(input, "control", 7) == 0)
        {
            char dev[64], act[16];
            if (sscanf(input, "control %63s %15s", dev, act) == 2)
            {
                cJSON *root = cJSON_CreateObject();
                cJSON_AddStringToObject(root, "device", dev);
                cJSON_AddStringToObject(root, "action", act);
                char *json_str = cJSON_PrintUnformatted(root);
                send_cmd_safe(TYPE_CONTROL, json_str);
                cJSON_free(json_str);
                cJSON_Delete(root);

                if (wait_response(&type, json) == 0)
                    printf("📥 控制结果：%s\n", json);
                else
                    printf("❌ 接收响应失败\n");
            }
            else
                printf("❌ 用法：control <设备> <on|off>，例如 control relay1 on\n");
        }
        else if (strncmp(input, "threshold", 9) == 0)
        {
            double temp = 0, hum = 0;
            if (sscanf(input, "threshold %lf %lf", &temp, &hum) == 2)
            {
                cJSON *root = cJSON_CreateObject();
                cJSON_AddNumberToObject(root, "temp", temp);
                cJSON_AddNumberToObject(root, "hum", hum);
                char *json_str = cJSON_PrintUnformatted(root);
                send_cmd_safe(TYPE_SET_THRESHOLD, json_str);
                cJSON_free(json_str);
                cJSON_Delete(root);

                if (wait_response(&type, json) == 0)
                    printf("📥 阈值已更新：%s\n", json);
                else
                    printf("❌ 接收响应失败\n");
            }
            else
                printf("❌ 用法：threshold <temp> <hum>，例如 threshold 30 70\n");
        }
        else
        {
            printf("❌ 未知指令，输入 latest / history [N] / subscribe / unsubscribe / control / threshold / exit\n");
        }
    }

    // 退出：通知两个线程停止，shutdown 让阻塞在 recv 的收包线程立刻返回
    g_running = 0;
    shutdown(sock, SHUT_RDWR);
    pthread_join(recv_tid, NULL);
    pthread_join(hb_tid, NULL);
    close(sock);
    printf("已断开连接。\n");
    return 0;
}

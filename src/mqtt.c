#include "mqtt.h"
#include <stdio.h>
#include <string.h>

#ifdef HAVE_MQTT

#include <mosquitto.h>
#include "control.h"
#include "cJSON.h"

// QoS 选 1（at least once）：传感器数据允许重复但不许静默丢；控制指令要保证至少送达一次。
// QoS 0 不重传、可能丢；QoS 2 恰好一次但开销大、有四次握手。物联网遥测/控制用 QoS 1 最平衡。
#define MQTT_QOS 1

#define MQTT_TOPIC_TEMP   "home/sensor/temperature"
#define MQTT_TOPIC_HUM    "home/sensor/humidity"
// 注意：控制指令用「精确 topic」，不能用 home/device/# 之类通配——否则网关自己发布的
// home/device/result 回执也会被 # 匹配到，形成「收到自己回执→再回执→再收到…」的死循环。
#define MQTT_TOPIC_CTRL   "home/device/control"
#define MQTT_TOPIC_RESULT "home/device/result"

static struct mosquitto *g_mosq = NULL;

// Broker 连上后的回调：这里订阅控制 topic
static void on_connect(struct mosquitto *mosq, void *userdata, int rc)
{
    (void)userdata;
    if (rc == 0)
    {
        printf("[MQTT] 已连接 Broker，订阅 %s\n", MQTT_TOPIC_CTRL);
        mosquitto_subscribe(mosq, NULL, MQTT_TOPIC_CTRL, MQTT_QOS);
    }
    else
    {
        fprintf(stderr, "[MQTT] 连接失败 rc=%d（%s）\n", rc, mosquitto_connack_string(rc));
    }
}

// 断线回调（配合 reconnect_delay 会自动重连）
static void on_disconnect(struct mosquitto *mosq, void *userdata, int rc)
{
    (void)mosq; (void)userdata;
    printf("[MQTT] 断开连接 rc=%d（自动重连中）\n", rc);
}

// 收到云端反向控制指令：{"device":"relay1","action":"on"} → 执行并回执
static void on_message(struct mosquitto *mosq, void *userdata, const struct mosquitto_message *msg)
{
    (void)mosq; (void)userdata;

    // 防御：只处理控制 topic（现在订阅已是精确 topic，这条基本不会触发，纯属保险）
    if (strcmp(msg->topic, MQTT_TOPIC_CTRL) != 0) return;

    // payload 是原始字节流，手动补 '\0' 才能当 C 字符串
    char payload[256];
    int len = msg->payloadlen < (int)sizeof(payload) - 1 ? msg->payloadlen : (int)sizeof(payload) - 1;
    memcpy(payload, msg->payload, len);
    payload[len] = '\0';

    printf("[MQTT] 收到控制指令 topic=%s payload=%s\n", msg->topic, payload);

    // 关键：device/action 必须「拷贝」出来再删 cJSON 树——valuestring 指向树内部内存，
    // 先删树再用就是 use-after-free（会读到垃圾串）。
    char device[64] = {0};
    char action[16] = {0};
    cJSON *root = cJSON_Parse(payload);
    if (root)
    {
        cJSON *d = cJSON_GetObjectItem(root, "device");
        cJSON *a = cJSON_GetObjectItem(root, "action");
        if (d && cJSON_IsString(d)) { strncpy(device, d->valuestring, sizeof(device) - 1); }
        if (a && cJSON_IsString(a)) { strncpy(action, a->valuestring, sizeof(action) - 1); }
        cJSON_Delete(root);
    }

    if (device[0] == '\0' || action[0] == '\0')
    {
        printf("[MQTT] 指令格式错误（缺 device/action），忽略\n");
        return;
    }

    int ok = 0;
    if      (strcmp(action, "on")  == 0) ok = (control_set(device, 1) == 0);
    else if (strcmp(action, "off") == 0) ok = (control_set(device, 0) == 0);

    mqtt_publish_result(device, ok);
}

int mqtt_init(const char *host, int port)
{
    mosquitto_lib_init();

    // clean_session=true：重连不恢复旧会话，网关是纯上报/执行端，无需 broker 记住订阅
    g_mosq = mosquitto_new("smart_gateway", true, NULL);
    if (!g_mosq)
    {
        fprintf(stderr, "[MQTT] mosquitto_new 失败\n");
        return -1;
    }

    mosquitto_connect_callback_set(g_mosq, on_connect);
    mosquitto_message_callback_set(g_mosq, on_message);
    mosquitto_disconnect_callback_set(g_mosq, on_disconnect);

    // 断线自动重连：首次等 2s，之后指数退避，上限 60s
    mosquitto_reconnect_delay_set(g_mosq, 2, 60, true);

    // keepalive 60s：broker 超过 1.5*keepalive 没收到报文就判定本网关掉线
    int rc = mosquitto_connect(g_mosq, host, port, 60);
    if (rc != MOSQ_ERR_SUCCESS)
    {
        fprintf(stderr, "[MQTT] connect 失败 rc=%d（%s）——网关继续运行，但 MQTT 不可用\n",
                rc, mosquitto_strerror(rc));
        return 0;   // 不致命：broker 没起也先让网关跑起来
    }

    // loop_start 起后台线程负责收发，之后 publish 可从任意线程安全调用
    rc = mosquitto_loop_start(g_mosq);
    if (rc != MOSQ_ERR_SUCCESS)
    {
        fprintf(stderr, "[MQTT] loop_start 失败 rc=%d\n", rc);
        return -1;
    }

    printf("[MQTT] 已启动，Broker=%s:%d\n", host, port);
    return 0;
}

void mqtt_publish_sensor(double temp, double hum)
{
    if (!g_mosq) return;

    char buf[64];
    snprintf(buf, sizeof(buf), "%.2f", temp);
    mosquitto_publish(g_mosq, NULL, MQTT_TOPIC_TEMP, (int)strlen(buf), buf, MQTT_QOS, false);

    snprintf(buf, sizeof(buf), "%.2f", hum);
    mosquitto_publish(g_mosq, NULL, MQTT_TOPIC_HUM, (int)strlen(buf), buf, MQTT_QOS, false);
}

void mqtt_publish_result(const char *device, int ok)
{
    if (!g_mosq) return;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device", device);
    cJSON_AddStringToObject(root, "result", ok ? "ok" : "failed");
    char *str = cJSON_PrintUnformatted(root);
    if (str)
    {
        mosquitto_publish(g_mosq, NULL, MQTT_TOPIC_RESULT, (int)strlen(str), str, MQTT_QOS, false);
        cJSON_free(str);
    }
    cJSON_Delete(root);
}

void mqtt_cleanup(void)
{
    if (g_mosq)
    {
        mosquitto_disconnect(g_mosq);
        mosquitto_loop_stop(g_mosq, true);
        mosquitto_destroy(g_mosq);
        g_mosq = NULL;
    }
    mosquitto_lib_cleanup();
}

#else  // !HAVE_MQTT：未装 libmosquitto 时降级为空操作

int mqtt_init(const char *host, int port)
{
    (void)host; (void)port;
    printf("[MQTT] 未编译（缺少 libmosquitto）。启用方式：apt install libmosquitto-dev mosquitto mosquitto-clients\n");
    return 0;
}
void mqtt_publish_sensor(double temp, double hum) { (void)temp; (void)hum; }
void mqtt_publish_result(const char *device, int ok) { (void)device; (void)ok; }
void mqtt_cleanup(void) {}

#endif

#ifndef MQTT_H
#define MQTT_H

// MQTT 上云通道（基于 libmosquitto，可选）
// - 传感器数据 publish 到 home/sensor/temperature、home/sensor/humidity
// - 订阅 home/device/control 接收反向控制指令，执行后回结果到 home/device/result
// 未安装 libmosquitto 时这些函数自动降级为空操作，网关照常编译运行。

// 连接 Broker 并启动后台收发线程（失败不致命，只打日志）
int  mqtt_init(const char *host, int port);
// 把最新一条温湿度发布到云端
void mqtt_publish_sensor(double temp, double hum);
// 把控制结果回执发布到云端
void mqtt_publish_result(const char *device, int ok);
// 关闭 MQTT 并释放资源
void mqtt_cleanup(void);

#endif

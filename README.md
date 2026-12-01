# 基于 Linux 的高并发智能家居网关

## 📖 项目简介
本项目是一个基于纯 C 语言与 Linux 系统调用开发的智能家居网关。采用 `epoll` 单线程事件驱动模型，结合线程池、SQLite、自定义二进制协议，实现了从硬件串口采集、数据持久化，到网络查询、主动推送、阈值告警、远程控制与 MQTT 上云的完整物联网闭环。

## ✨ 核心特性
- **高并发架构**：采用 `epoll` (ET模式) 统一管理串口、网络与定时器 (`timerfd`)。
- **协议解析**：自定义“定长头+变长体+校验和”的二进制帧协议，彻底解决 TCP 粘包/半包问题。
- **异步解耦**：手写基于互斥锁与条件变量的线程池，将耗时的数据库查询与主 I/O 线程解耦。
- **周期推送**：基于 `timerfd` 实现客户端订阅功能，定时主动推送最新传感器数据。
- **阈值告警广播**：传感器超阈值时主动广播给**所有在线客户端**（带迟滞带，边沿触发防刷屏），阈值可运行时调整。
- **心跳保活 + 超时清理**：客户端定期心跳，服务端每 2 秒扫描一次，超过 10 秒无动静自动回收连接。
- **上下线事件通知**：客户端接入/断开时广播系统消息，其余在线端实时可见。
- **MQTT 上云**：传感器数据 publish 到 `home/sensor/*`，订阅 `home/device/control` 接收云端反向控制并回执 `home/device/result`。
- **远程控制**：客户端发指令控制继电器/LED（写模拟设备文件），网关回执执行结果。
- **优雅停机**：捕获 `SIGINT`/`SIGTERM`/`SIGPIPE`，退出时安全释放线程池、数据库、MQTT 与文件描述符。

## 🛠️ 技术栈
`C` / `Linux` / `epoll` / `线程池` / `SQLite` / `cJSON` / `termios` / `libmosquitto` / `Makefile`

## 🚀 编译与运行
1. 编译：`make`（MQTT 自动检测：装了 `libmosquitto` 就编译上云，没装则自动降级为无 MQTT）
2. 一键启动测试环境：`./run.sh`
3. 运行客户端：`./client`（支持 latest / history / subscribe / control / threshold / exit）
4. 压测：`./stress 200 100`（200 并发连接、每连接 100 请求）

## 🌐 MQTT 上云（可选，1~2 天）

```bash
# 1. 安装依赖
sudo apt install libmosquitto-dev mosquitto mosquitto-clients

# 2. 启动 broker（默认 localhost:1883）
mosquitto -d -p 1883

# 3. 订阅云端遥测数据
mosquitto_sub -t 'home/sensor/#' -v

# 4. 云端反向控制（网关订阅 home/device/control）
mosquitto_pub -t home/device/control -m '{"device":"relay1","action":"on"}'

# 5. 看网关回执
mosquitto_sub -t home/device/result -C 1
```

Topic 约定：

| 方向        | Topic                    | 说明                          |
| ----------- | ------------------------ | ----------------------------- |
| 网关 → 云端 | `home/sensor/temperature` | 温度（payload 为数值字符串）     |
| 网关 → 云端 | `home/sensor/humidity`    | 湿度                           |
| 云端 → 网关 | `home/device/control`     | 控制指令 `{"device","action"}`  |
| 网关 → 云端 | `home/device/result`      | 控制回执 `{"device","result"}`  |

> QoS 选 1（at least once）：传感器数据允许重复但不许静默丢，控制指令要保证至少送达一次。

## 💡 关键设计
- **告警边沿触发 + 迟滞带**：只在「正常→超阈值」「超阈值→恢复」两个边沿广播，避免传感器在阈值附近抖动时反复刷屏；恢复线 = 阈值 − 1.0 迟滞带。
- **心跳单向存活信号**：客户端每 3 秒发一帧心跳（不要求回包），服务端在收到任何字节时刷新 `last_active`；独立 `timerfd` 每 2 秒扫一遍超时连接。
- **广播 vs 订阅**：`subscribe` 推送只发给订阅者；告警/上下线事件用 `broadcast_to_all` 发给全体在线端——运维事件必须人人可见。
- **客户端收包线程**：网关会主动推告警/事件/推送，客户端用单独线程收包分发（响应帧交接给主线程、广播帧直接打印），避免广播帧插在请求-响应之间造成错位。
- **MQTT 精确 topic 订阅**：控制指令订阅精确 topic `home/device/control`，不能用 `home/device/#`——否则自己发布的 `home/device/result` 回执会被 `#` 匹配，形成「收自己回执→再回执」的死循环。

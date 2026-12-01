#include "control.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

// 模拟「设备文件」所在的目录。
// 在真实的嵌入式硬件里，控制硬件的引脚（GPIO）就是往类似 /sys/class/gpio/gpioN/ 目录下写 1 或 0。
// 这里用 /tmp 目录来模拟，方便我们在电脑上测试。
#define CONTROL_DIR "/tmp"

// 🔥 核心安全机制：设备白名单！
// 假设客户端发来 {"device":"relay1", "action":"on"}，我们只允许操作这 3 个名字。
// 如果不加这个白名单，黑客故意发 {"device":"../../etc/passwd"}，就会把你的系统文件覆盖掉（这叫路径穿越攻击）。
static const char *g_known_devices[] = { "relay1", "relay2", "led1", "aircon", "tv" };

// 计算白名单里有几个设备（这行代码算出来是 3 个）
#define KNOWN_DEVICE_COUNT (sizeof(g_known_devices) / sizeof(g_known_devices[0]))

// 真正的控制函数，传进来设备名和开关状态（1是开，0是关）
int control_set(const char *device, int on_off)
{
    // 1. 查白名单：确保客户端发来的设备名是我们认识的
    int known = 0; // 先假设不认识
    for (int i = 0; i < (int)KNOWN_DEVICE_COUNT; i++)
    {
        // 如果客户端传来的名字，跟白名单里的某一个完全一样
        if (strcmp(device, g_known_devices[i]) == 0)
        {
            known = 1; // 标记为认识
            break;     // 找到了就退出循环
        }
    }
    // 如果循环完了 known 还是 0，说明是非法设备，直接拒绝服务
    if (!known)
    {
        fprintf(stderr, "[控制] 未知设备: %s\n", device);
        return -1; 
    }

    // 2. 拼接文件路径。
    // 比如 device 是 relay1，拼出来的 path 就是 "/tmp/gateway-relay1.state"
    // 注意这里用的是 snprintf，它限制了长度（sizeof(path)），比 sprintf 安全，不怕溢出。
    char path[256];
    snprintf(path, sizeof(path), "%s/gateway-%s.state", CONTROL_DIR, device);

    // 3. 打开并写入文件（模拟向硬件写电平）
    // O_WRONLY: 只写模式
    // O_CREAT:  如果文件不存在就创建
    // O_TRUNC:  如果文件已存在，就清空里面的旧内容（保证只保留最新状态）
    // 0644:     文件权限，代表所有者可读写，其他人只能读
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
    {
        perror("[控制] 打开设备文件失败");
        return -1;
    }

    // 把数字转换成字符串，要开就写 "1\n" 代表高电平，要关就写 "0\n" 代表低电平
    const char *val = on_off ? "1\n" : "0\n";
    
    // 真正写文件
    ssize_t n = write(fd, val, strlen(val));
    
    // 关闭文件，释放资源
    close(fd);
    
    // 如果写入失败，报错
    if (n < 0)
    {
        perror("[控制] 写设备文件失败");
        return -1;
    }

    // 成功日志，打印出写入的路径
    printf("[控制] %s -> %s（已写 %s）\n", device, on_off ? "开/ON" : "关/OFF", path);
    return 0; // 返回 0 代表成功
}
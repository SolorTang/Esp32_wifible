/**
 ***************************************************************************************************
 * 实验简介
 * 实验名称：Smartconfig一键配网实验(ESP32-PICO-D4)
 * 实验平台：ESP32-PICO-D4
 * 实验目的：学习Smartconfig一键配网

 ***************************************************************************************************
 * 硬件资源及引脚分配(依据 ESP32-PICO-D4 引脚分配表)
 * 1 OLED(SSD1306 0.96寸 I2C)
 *      OLED_RES  --> IO18
 *      OLED_I2C_SDA --> IO19
 *      OLED_I2C_SCK --> IO22
 * 2 I2C0 (电源管理/NFC总线)
 *      I2C0_SDA --> IO0    (BQ51221无线充电接收, M24SR02 NFC, LIS2DH12)
 *      I2C0_SCL --> IO4
 * 3 I2C1 (充电管理总线)
 *      I2C1_SCL --> IO13   (BQ24295充电管理, ADS7142辅压检测)
 *      I2C1_SDA --> IO15
 * 4 其他引脚(按引脚分配表预留, 本实验未使用)
 *      IO5  NFCRF_EN    IO18 OLED_RES
 *      IO21 TSC_PWR     IO23 NFC_INT
 *      IO25 TYPEC_Charge IO26 TYPEC_INT1
 *      IO27 VALVE_SAFTY IO32 ON_OFF
 *      IO33 RES_1052    IO34 AD_RDY
 *      IO35 TYPEC_DET

 ***************************************************************************************************
 * 实验现象
 * 1 上电后OLED显示"ESP32-PICO-D4"标题及电源/NFC芯片状态:
 *      BQ51221 ID / RX状态, BQ24295充电状态, M24SR02 NFC UID。
 * 2 一键配网(SmartConfig)连接过程：
 *   设备进入初始化状态，开启混监听所有网络数据包,此时OLED显示"In distribution net..."。
 *   手机连上自己的WiFi，开启APP(EspTouch软件)软件，输入手机所在WiFi密码，请求配网，发送UDP广播包。
 *   ESP32 通过UDP包(长度)获取配置信息捕捉到路由SSID和PASSWD，连接路由器,此时OLED显示路由的账号与密码。
 * 3 连接APP服务端成功后，OLED显示"Connected / Server:ip:port"，并通过TCP实时发送数据。

 ***************************************************************************************************
 * 注意事项
 * 1 芯片目标为 esp32 (ESP32-PICO-D4为ESP32经典双核芯片), Flash为4MB。
 * 2 OLED为软件模拟I2C(IO19/IO22), I2C0/I2C1使用硬件I2C控制器。
 * 3 BQ51221与BQ24295的I2C地址均为0x6B, 故分别挂在I2C0与I2C1两条总线上。
 * 4 电源/NFC芯片的寄存器定义请以各芯片数据手册为准, 可按实际硬件调整。

 ***********************************************************************************************************
 * 公司名称：广州市星翼电子科技有限公司（正点原子）
 * 电话号码：020-38271790
 * 传真号码：020-36773971
 * 公司网址：www.alientek.com
 * 购买地址：zhengdianyuanzi.tmall.com
 * 技术论坛：http://www.openedv.com/forum.php
 * 最新资料：www.openedv.com/docs/index.html
 *
 * 在线视频：www.yuanzige.com
 * B 站视频：space.bilibili.com/394620890
 * 公 众 号：mp.weixin.qq.com/s/y--mG3qQT8gop0VRuER9bw
 * 抖    音：douyin.com/user/MS4wLjABAAAAi5E95JUBpqsW5kgMEaagtIITIl15hAJvMO8vQMV1tT6PEsw-V5HbkNLlLMkFf1Bd
 ***********************************************************************************************************
 */

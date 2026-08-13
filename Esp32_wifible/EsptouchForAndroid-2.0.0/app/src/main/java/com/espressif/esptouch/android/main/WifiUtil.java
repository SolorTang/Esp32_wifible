package com.espressif.esptouch.android.main;

import android.content.Context;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;

import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

public class WifiUtil {
    public static class SSID_INFO {
        public String ssid;
        public String bssid;
    }

    public static SSID_INFO getCurrentSsid(Context context) {
        WifiManager wm = (WifiManager) context.getApplicationContext()
                .getSystemService(Context.WIFI_SERVICE);
        if (wm == null) {
            return null;
        }
        WifiInfo info = wm.getConnectionInfo();
        if (info == null) {
            return null;
        }
        SSID_INFO result = new SSID_INFO();
        String ssid = info.getSSID();
        if (ssid != null && ssid.startsWith("\"") && ssid.endsWith("\"")) {
            ssid = ssid.substring(1, ssid.length() - 1);
        }
        result.ssid = ssid;
        result.bssid = info.getBSSID();
        return result;
    }

    /**
     * 获取本机 WiFi 局域网 IPv4 地址(供 OTA 固件服务器 URL 使用)
     * 优先取 WifiManager 的 IP, 失败时回退遍历网络接口(兼容安卓模拟器虚拟网络)
     */
    public static String getLocalIpAddress(Context context) {
        WifiManager wm = (WifiManager) context.getApplicationContext()
                .getSystemService(Context.WIFI_SERVICE);
        if (wm != null) {
            WifiInfo info = wm.getConnectionInfo();
            if (info != null) {
                int ip = info.getIpAddress();
                if (ip != 0) {
                    return String.format(Locale.CHINA, "%d.%d.%d.%d",
                            (ip & 0xff), (ip >> 8) & 0xff, (ip >> 16) & 0xff, (ip >> 24) & 0xff);
                }
            }
        }
        /* 回退: 遍历网络接口, 取第一个非回环 IPv4 地址 */
        try {
            for (NetworkInterface ni : Collections.list(NetworkInterface.getNetworkInterfaces())) {
                if (!ni.isUp() || ni.isLoopback()) {
                    continue;
                }
                for (InetAddress addr : Collections.list(ni.getInetAddresses())) {
                    if (addr instanceof Inet4Address && !addr.isLoopbackAddress()) {
                        return addr.getHostAddress();
                    }
                }
            }
        } catch (Exception ignored) {
        }
        return null;
    }
}

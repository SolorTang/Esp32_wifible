package com.espressif.esptouch.android.main;

import android.content.Context;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;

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
}

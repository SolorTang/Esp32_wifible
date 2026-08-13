package com.espressif.esptouch.android.main;

import com.espressif.esptouch.android.R;

import android.Manifest;
import android.annotation.SuppressLint;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanFilter;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.NetworkInfo;
import android.net.Uri;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelUuid;
import android.text.TextUtils;
import android.widget.Button;
import android.widget.EditText;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.app.ActivityCompat;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.PrintWriter;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.UUID;

public class BleServerActivity extends AppCompatActivity {

    /* ESP32 配网 GATT 服务 UUID(与固件一致) */
    private static final UUID SVC_UUID = UUID.fromString("0000ffe0-0000-1000-8000-00805f9b34fb");
    private static final UUID SSID_UUID = UUID.fromString("0000ffe1-0000-1000-8000-00805f9b34fb");
    private static final UUID PASS_UUID = UUID.fromString("0000ffe2-0000-1000-8000-00805f9b34fb");
    private static final UUID CMD_UUID = UUID.fromString("0000ffe3-0000-1000-8000-00805f9b34fb");
    private static final UUID STAT_UUID = UUID.fromString("0000ffe4-0000-1000-8000-00805f9b34fb");

    private static final String DEVICE_NAME_PREFIX = "ESP32-S3-PROV";

    /* compileSdk 30 无 API 31 权限常量, 直接使用字符串(运行时生效) */
    private static final String PERM_BLUETOOTH_SCAN = "android.permission.BLUETOOTH_SCAN";
    private static final String PERM_BLUETOOTH_CONNECT = "android.permission.BLUETOOTH_CONNECT";
    private static final int ANDROID_S = 31;
    private static final String NSD_SERVICE_NAME = "ESP32-SERVER";
    private static final String NSD_SERVICE_TYPE = "_esp32server._tcp";
    private static final int SERVER_PORT = 15150;

    /* OTA 升级: HTTP 固件服务器 */
    private static final int OTA_PORT = 18888;
    private static final String OTA_FW_FILE = "firmware.bin";
    private static final int REQ_OPEN_DOCUMENT = 200;

    private static final int REQ_PERMISSION = 100;
    private static final long SCAN_TIMEOUT_MS = 15000;

    /* ---- 系统服务 ---- */
    private BluetoothManager mBtManager;
    private BluetoothAdapter mBtAdapter;
    private BluetoothLeScanner mScanner;
    private NsdManager mNsdManager;
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private BroadcastReceiver mNetworkReceiver;
    private String mLastRegisteredIp = ""; /* 上次注册mDNS时的本机IP */

    /* ---- BLE 状态 ---- */
    private BluetoothGatt mGatt;
    private BluetoothGattCharacteristic mSsidChar;
    private BluetoothGattCharacteristic mPassChar;
    private BluetoothGattCharacteristic mCmdChar;
    private BluetoothGattCharacteristic mStatChar;
    private boolean mBleReady;
    private boolean mConnecting;

    /* 配网串行写入: Android BLE 同一连接同一时刻仅允许一个未完成的写操作 */
    private int mProvisionStep;
    private String mSsid;
    private String mPass;

    /* ---- TCP 服务端 ---- */
    private ServerSocket mServerSocket;
    private TcpServerThread mTcpThread;

    /* ---- OTA 升级 ---- */
    private Button mOtaBtn;
    private TextView mOtaStateTv;
    private FwServerThread mFwServer;
    private volatile PrintWriter mClientWriter; /* 当前ESP32连接的发送通道 */
    private boolean mOtaBusy;

    /* ---- UI ---- */
    private TextView mBtStateTv;
    private TextView mServerStateTv;
    private TextView mLogTv;
    private EditText mSsidEt;
    private EditText mPassEt;
    private Button mScanBtn;
    private Button mProvisionBtn;
    private ScrollView mLogScroll;
    private int mDataCount;

    private final StringBuilder mLogBuilder = new StringBuilder();

    /* ================= 生命周期 ================= */

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_ble_server);

        mBtStateTv = findViewById(R.id.btStateTv);
        mServerStateTv = findViewById(R.id.serverStateTv);
        mLogTv = findViewById(R.id.logTv);
        mLogScroll = findViewById(R.id.logScroll);
        mSsidEt = findViewById(R.id.ssidEt);
        mPassEt = findViewById(R.id.passEt);
        mScanBtn = findViewById(R.id.scanBtn);
        mProvisionBtn = findViewById(R.id.provisionBtn);
        mOtaBtn = findViewById(R.id.otaBtn);
        mOtaStateTv = findViewById(R.id.otaStateTv);

        mScanBtn.setOnClickListener(v -> startBleScan());
        mProvisionBtn.setOnClickListener(v -> provisionViaBle());
        mOtaBtn.setOnClickListener(v -> pickFirmware());

        /* 自动填充当前 WiFi 名称 */
        fillCurrentSsid();
        /* 监听 WiFi 变化: 手机IP变化后自动重新注册 mDNS(否则广播旧IP) */
        registerNetworkReceiver();

        if (!checkPermissions()) {
            requestPermissions();
            return;
        }
        initBle();
        startTcpServer();
        startNsdService();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (mNetworkReceiver != null) {
            try {
                unregisterReceiver(mNetworkReceiver);
            } catch (Exception ignored) {
            }
            mNetworkReceiver = null;
        }
        stopBle();
        stopTcpServer();
        stopNsdService();
        stopFwServer();
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, @Nullable Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_OPEN_DOCUMENT && resultCode == RESULT_OK && data != null) {
            final Uri uri = data.getData();
            if (uri != null) {
                /* 拷贝固件到内部存储, 后台线程执行 */
                new Thread(() -> copyFirmwareToStorage(uri)).start();
            }
        }
    }

    /* ================= 权限 ================= */

    private boolean checkPermissions() {
        List<String> need = new ArrayList<>();
        if (Build.VERSION.SDK_INT >= ANDROID_S) {
            if (checkSelfPermission(PERM_BLUETOOTH_SCAN) != PackageManager.PERMISSION_GRANTED) {
                need.add(PERM_BLUETOOTH_SCAN);
            }
            if (checkSelfPermission(PERM_BLUETOOTH_CONNECT) != PackageManager.PERMISSION_GRANTED) {
                need.add(PERM_BLUETOOTH_CONNECT);
            }
        } else {
            if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) != PackageManager.PERMISSION_GRANTED) {
                need.add(Manifest.permission.ACCESS_FINE_LOCATION);
            }
        }
        return need.isEmpty();
    }

    private void requestPermissions() {
        List<String> need = new ArrayList<>();
        if (Build.VERSION.SDK_INT >= ANDROID_S) {
            need.add(PERM_BLUETOOTH_SCAN);
            need.add(PERM_BLUETOOTH_CONNECT);
        } else {
            need.add(Manifest.permission.ACCESS_FINE_LOCATION);
        }
        ActivityCompat.requestPermissions(this, need.toArray(new String[0]), REQ_PERMISSION);
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, @NonNull String[] permissions, @NonNull int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQ_PERMISSION) {
            boolean granted = grantResults.length > 0;
            for (int r : grantResults) {
                granted = granted && r == PackageManager.PERMISSION_GRANTED;
            }
            if (granted) {
                initBle();
                startTcpServer();
                startNsdService();
            } else {
                Toast.makeText(this, "需要蓝牙与定位权限才能使用", Toast.LENGTH_LONG).show();
            }
        }
    }

    /* ================= BLE ================= */

    @SuppressLint("MissingPermission")
    private void initBle() {
        mBtManager = (BluetoothManager) getSystemService(Context.BLUETOOTH_SERVICE);
        if (mBtManager == null) {
            appendLog("此设备不支持蓝牙");
            return;
        }
        mBtAdapter = mBtManager.getAdapter();
        if (mBtAdapter == null || !mBtAdapter.isEnabled()) {
            mBtStateTv.setText("蓝牙状态: 未开启(请先打开蓝牙)");
            appendLog("请先打开手机蓝牙");
            return;
        }
        mBtStateTv.setText("蓝牙状态: 已开启");
        mScanner = mBtAdapter.getBluetoothLeScanner();
    }

    @SuppressLint("MissingPermission")
    private void startBleScan() {
        if (mBtAdapter == null || mScanner == null) {
            Toast.makeText(this, "蓝牙未就绪", Toast.LENGTH_SHORT).show();
            return;
        }
        appendLog("正在扫描 ESP32 设备(" + DEVICE_NAME_PREFIX + ")...");
        mScanBtn.setEnabled(false);

        List<ScanFilter> filters = new ArrayList<>();
        filters.add(new ScanFilter.Builder()
                .setServiceUuid(new ParcelUuid(SVC_UUID))
                .build());

        ScanSettings settings = new ScanSettings.Builder()
                .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                .build();

        mScanner.startScan(filters, settings, mScanCallback);

        /* 15s 超时停止扫描 */
        mHandler.postDelayed(() -> {
            if (mScanner != null) {
                mScanner.stopScan(mScanCallback);
            }
            mScanBtn.setEnabled(true);
            if (!mBleReady) {
                appendLog("扫描超时, 请确认 ESP32 已上电并处于配网状态");
            }
        }, SCAN_TIMEOUT_MS);
    }

    private final ScanCallback mScanCallback = new ScanCallback() {
        @SuppressLint("MissingPermission")
        @Override
        public void onScanResult(int callbackType, ScanResult result) {
            BluetoothDevice device = result.getDevice();
            String name = device.getName();
            /* 按设备名或服务UUID过滤 */
            if ((name != null && name.contains(DEVICE_NAME_PREFIX))) {
                mScanner.stopScan(mScanCallback);
                mScanBtn.setEnabled(true);
                /* 去重: 广播可能重复上报, 避免对同一设备重复 connectGatt
                 * 重复连接会导致旧连接失效, 写入时报 No connection */
                if (mConnecting || mBleReady) {
                    appendLog("忽略重复的扫描结果: " + name);
                    return;
                }
                mConnecting = true;
                appendLog("发现设备: " + name + " (" + device.getAddress() + ")");
                connectToDevice(device);
            }
        }

        @Override
        public void onScanFailed(int errorCode) {
            mScanBtn.setEnabled(true);
            appendLog("扫描失败, code=" + errorCode);
        }
    };

    @SuppressLint("MissingPermission")
    private void connectToDevice(BluetoothDevice device) {
        appendLog("正在连接 " + device.getName());
        mGatt = device.connectGatt(this, false, mGattCallback);
    }

    private final BluetoothGattCallback mGattCallback = new BluetoothGattCallback() {
        @SuppressLint("MissingPermission")
        @Override
        public void onConnectionStateChange(BluetoothGatt gatt, int status, int newState) {
            if (newState == BluetoothGatt.STATE_CONNECTED) {
                appendLog("BLE 已连接, 发现服务中...");
                gatt.discoverServices();
            } else if (newState == BluetoothGatt.STATE_DISCONNECTED) {
                mBleReady = false;
                mConnecting = false;
                mProvisionStep = 0;
                appendLog("BLE 已断开");
            }
        }

        @SuppressLint("MissingPermission")
        @Override
        public void onServicesDiscovered(BluetoothGatt gatt, int status) {
            if (status != BluetoothGatt.GATT_SUCCESS) {
                appendLog("服务发现失败, status=" + status);
                return;
            }
            BluetoothGattService svc = gatt.getService(SVC_UUID);
            if (svc == null) {
                appendLog("未找到配网服务, 请确认固件已烧录");
                return;
            }
            mSsidChar = svc.getCharacteristic(SSID_UUID);
            mPassChar = svc.getCharacteristic(PASS_UUID);
            mCmdChar = svc.getCharacteristic(CMD_UUID);
            mStatChar = svc.getCharacteristic(STAT_UUID);

            if (mStatChar != null) {
                gatt.setCharacteristicNotification(mStatChar, true);
                BluetoothGattDescriptor desc = mStatChar.getDescriptor(
                        UUID.fromString("00002902-0000-1000-8000-00805f9b34fb"));
                if (desc != null) {
                    desc.setValue(BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE);
                    gatt.writeDescriptor(desc);
                }
                gatt.readCharacteristic(mStatChar);
            }
            mBleReady = true;
            mConnecting = false;
            appendLog("配网服务就绪, 请输入 WiFi 信息后点击配网");
        }

        @Override
        public void onCharacteristicRead(BluetoothGatt gatt, BluetoothGattCharacteristic characteristic, int status) {
            if (status == BluetoothGatt.GATT_SUCCESS && characteristic.getUuid().equals(STAT_UUID)) {
                appendLog("当前设备状态: " + characteristic.getStringValue(0));
            }
        }

        @Override
        public void onCharacteristicChanged(BluetoothGatt gatt, BluetoothGattCharacteristic characteristic) {
            if (characteristic.getUuid().equals(STAT_UUID)) {
                String status = characteristic.getStringValue(0);
                appendLog("配网状态: " + status);
                if ("WIFI_CONNECTED".equals(status)) {
                    Toast.makeText(BleServerActivity.this, "配网成功! 设备已连接WiFi", Toast.LENGTH_LONG).show();
                    mProvisionBtn.setEnabled(true);
                } else if ("WIFI_FAILED".equals(status)) {
                    Toast.makeText(BleServerActivity.this, "配网失败, 请检查 WiFi 密码", Toast.LENGTH_LONG).show();
                    mProvisionBtn.setEnabled(true);
                }
            }
        }

        @SuppressLint("MissingPermission")
        @Override
        public void onCharacteristicWrite(BluetoothGatt gatt, BluetoothGattCharacteristic characteristic, int status) {
            appendLog("已写入: " + characteristic.getUuid().toString().substring(4, 8) + "  status=" + status);
            if (mProvisionStep > 0) {
                if (status == BluetoothGatt.GATT_SUCCESS) {
                    mProvisionStep++;
                    writeProvisionStep();
                } else {
                    appendLog("写入失败 status=" + status + ", 请重试");
                    mProvisionBtn.setEnabled(true);
                    mProvisionStep = 0;
                }
            }
        }
    };

    @SuppressLint("MissingPermission")
    private void provisionViaBle() {
        mSsid = mSsidEt.getText().toString().trim();
        mPass = mPassEt.getText().toString().trim();
        if (TextUtils.isEmpty(mSsid)) {
            Toast.makeText(this, "请输入 WiFi 名称", Toast.LENGTH_SHORT).show();
            return;
        }
        if (!mBleReady || mGatt == null || mSsidChar == null) {
            Toast.makeText(this, "请先扫描并连接 ESP32", Toast.LENGTH_SHORT).show();
            return;
        }
        mProvisionBtn.setEnabled(false);
        appendLog("发送配网信息: SSID=" + mSsid + " PASS=" + mPass);

        /* Android BLE 同一连接同一时刻仅支持一个未完成的写操作,
           必须等待 onCharacteristicWrite 回调后再写下一个特征 */
        mProvisionStep = 1;
        writeProvisionStep();
    }

    @SuppressLint("MissingPermission")
    private void writeProvisionStep() {
        BluetoothGattCharacteristic chr;
        String value;
        switch (mProvisionStep) {
            case 1:
                chr = mSsidChar;
                value = mSsid;
                break;
            case 2:
                chr = mPassChar;
                value = mPass;
                break;
            case 3:
                chr = mCmdChar;
                value = "CONNECT";
                break;
            default:
                mProvisionStep = 0;
                return;
        }
        if (chr == null) {
            appendLog("写入失败: 特征不可用 step=" + mProvisionStep);
            mProvisionBtn.setEnabled(true);
            mProvisionStep = 0;
            return;
        }
        chr.setValue(value);
        chr.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
        mGatt.writeCharacteristic(chr);
    }

    @SuppressLint("MissingPermission")
    private void stopBle() {
        if (mScanner != null) {
            mScanner.stopScan(mScanCallback);
        }
        if (mGatt != null) {
            mGatt.disconnect();
            mGatt.close();
            mGatt = null;
        }
    }

    /* ================= TCP 服务端 ================= */

    private void startTcpServer() {
        mTcpThread = new TcpServerThread();
        mTcpThread.start();
    }

    private void stopTcpServer() {
        if (mTcpThread != null) {
            mTcpThread.interrupt();
            try {
                if (mServerSocket != null) {
                    mServerSocket.close();
                }
            } catch (IOException ignored) {
            }
            mTcpThread = null;
        }
    }

    private class TcpServerThread extends Thread {
        @Override
        public void run() {
            try {
                mServerSocket = new ServerSocket(SERVER_PORT);
                runOnUiThread(() -> mServerStateTv.setText("TCP Server: 已启动 (端口 " + SERVER_PORT + ")"));
                appendLog("TCP 服务端已启动, 端口=" + SERVER_PORT);
                while (!isInterrupted()) {
                    final Socket client = mServerSocket.accept();
                    runOnUiThread(() -> {
                        appendLog("ESP32 已通过 TCP 连接: " + client.getInetAddress().getHostAddress());
                        mServerStateTv.setText("TCP Server: ESP32 已连接");
                    });
                    new ClientThread(client).start();
                }
            } catch (IOException e) {
                if (!isInterrupted()) {
                    runOnUiThread(() -> mServerStateTv.setText("TCP Server: 启动失败 " + e.getMessage()));
                }
            }
        }
    }

    private class ClientThread extends Thread {
        private final Socket mClient;

        ClientThread(Socket client) {
            mClient = client;
        }

        @Override
        public void run() {
            try {
                BufferedReader reader = new BufferedReader(new InputStreamReader(mClient.getInputStream()));
                PrintWriter writer = new PrintWriter(mClient.getOutputStream(), true);
                /* 记录当前ESP32连接的发送通道(OTA命令下发用) */
                mClientWriter = writer;
                String line;
                while ((line = reader.readLine()) != null) {
                    final String data = line;
                    runOnUiThread(() -> {
                        mDataCount++;
                        appendLog("[" + mClient.getInetAddress().getHostAddress() + "] 收到数据: " + data
                                + "   (累计 " + mDataCount + " 条)");
                        /* 解析 ESP32 回传的 OTA 升级状态 */
                        handleOtaStatus(data);
                    });
                    /* 回发确认, 展示双向交互 */
                    writer.println("APP-ACK: 收到第 " + mDataCount + " 条数据");
                }
            } catch (IOException ignored) {
            } finally {
                /* 连接断开, 清除发送通道 */
                mClientWriter = null;
                try {
                    mClient.close();
                } catch (IOException ignored) {
                }
                runOnUiThread(() -> appendLog("ESP32 连接已断开"));
            }
        }
    }

    /* ================= OTA 固件升级 ================= */

    private void pickFirmware() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("application/octet-stream");
        intent.putExtra(Intent.EXTRA_MIME_TYPES, new String[]{"application/octet-stream", "*/*"});
        try {
            startActivityForResult(intent, REQ_OPEN_DOCUMENT);
        } catch (Exception e) {
            Toast.makeText(this, "无法打开文件选择器: " + e.getMessage(), Toast.LENGTH_LONG).show();
        }
    }

    private void copyFirmwareToStorage(Uri uri) {
        try {
            InputStream in = getContentResolver().openInputStream(uri);
            if (in == null) {
                appendLog("无法读取所选固件文件");
                return;
            }
            File out = new File(getFilesDir(), OTA_FW_FILE);
            try (InputStream is = in; FileOutputStream fos = new FileOutputStream(out)) {
                byte[] buf = new byte[8192];
                int n;
                while ((n = is.read(buf)) != -1) {
                    fos.write(buf, 0, n);
                }
            }
            appendLog("固件已保存: " + out.getAbsolutePath() + " (" + out.length() + " bytes)");
            /* startOta 内含 Toast/UI 操作, 必须回主线程执行 */
            runOnUiThread(() -> startOta());
        } catch (IOException e) {
            appendLog("保存固件失败: " + e.getMessage());
        }
    }

    private void startOta() {
        if (mOtaBusy) {
            Toast.makeText(this, "OTA 正在进行中", Toast.LENGTH_SHORT).show();
            return;
        }
        File fw = new File(getFilesDir(), OTA_FW_FILE);
        if (!fw.exists() || fw.length() == 0) {
            Toast.makeText(this, "固件文件不存在", Toast.LENGTH_SHORT).show();
            return;
        }
        String ip = WifiUtil.getLocalIpAddress(this);
        if (ip == null) {
            appendLog("获取本机 WiFi IP 失败, 无法启动 OTA");
            Toast.makeText(this, "请先连接 WiFi", Toast.LENGTH_LONG).show();
            return;
        }
        if (mClientWriter == null) {
            appendLog("ESP32 尚未通过 TCP 连接, 无法下发 OTA 命令");
            Toast.makeText(this, "ESP32 尚未连接, 请等待 TCP 连接成功", Toast.LENGTH_LONG).show();
            return;
        }
        /* 启动 HTTP 固件服务器 */
        if (mFwServer == null || !mFwServer.isAlive()) {
            mFwServer = new FwServerThread();
            mFwServer.start();
        }
        final String url = "http://" + ip + ":" + OTA_PORT + "/" + OTA_FW_FILE;
        mOtaStateTv.setText("OTA: 固件服务器 " + url);
        appendLog("OTA 固件服务器: " + url);

        mOtaBusy = true;
        mOtaBtn.setEnabled(false);
        /* socket 写入必须在后台线程执行, 避免 NetworkOnMainThreadException */
        new Thread(() -> {
            PrintWriter w = mClientWriter;
            if (w == null) {
                appendLog("ESP32 连接已断开, 无法发送 OTA 命令");
                return;
            }
            try {
                w.println("OTA:" + url);
                appendLog("已向 ESP32 发送 OTA 命令: " + url);
            } catch (Exception e) {
                appendLog("OTA 命令发送失败: " + e.getMessage());
            }
        }, "ota-cmd-sender").start();
    }

    /* 处理 ESP32 回传的 OTA 状态: OTA_START / OTA_PROGRESS:x% / OTA_SUCCESS / OTA_FAIL */
    private void handleOtaStatus(String data) {
        if (!data.startsWith("OTA_")) {
            return;
        }
        mOtaStateTv.setText("OTA: " + data);
        if (data.startsWith("OTA_START")) {
            appendLog("OTA: ESP32 开始下载固件...");
        } else if (data.startsWith("OTA_PROGRESS")) {
            appendLog("OTA: " + data);
        } else if (data.startsWith("OTA_SUCCESS")) {
            mOtaBtn.setEnabled(true);
            mOtaBusy = false;
            Toast.makeText(this, "OTA 升级成功, 设备正在重启", Toast.LENGTH_LONG).show();
        } else if (data.startsWith("OTA_FAIL")) {
            mOtaBtn.setEnabled(true);
            mOtaBusy = false;
            Toast.makeText(this, "OTA 升级失败: " + data, Toast.LENGTH_LONG).show();
        }
    }

    /* HTTP 固件服务器: 提供 /firmware.bin 供 ESP32 通过 HTTPS OTA 下载 */
    private class FwServerThread extends Thread {
        private ServerSocket mSrv;

        @Override
        public void run() {
            try {
                mSrv = new ServerSocket(OTA_PORT);
                appendLog("OTA HTTP 固件服务器已启动, 端口=" + OTA_PORT);
                while (!isInterrupted()) {
                    try {
                        Socket s = mSrv.accept();
                        handleClient(s);
                    } catch (IOException e) {
                        if (isInterrupted()) {
                            break;
                        }
                        appendLog("OTA HTTP 请求处理异常: " + e.getMessage());
                    }
                }
            } catch (IOException e) {
                if (!isInterrupted()) {
                    appendLog("OTA HTTP 固件服务器启动失败: " + e.getMessage());
                }
            }
        }

        private void handleClient(Socket s) {
            try {
                BufferedReader r = new BufferedReader(new InputStreamReader(s.getInputStream()));
                String line = r.readLine();
                if (line == null) {
                    return;
                }
                if (line.startsWith("GET ")) {
                    String path = line.substring(4).trim();
                    int q = path.indexOf(' ');
                    if (q >= 0) {
                        path = path.substring(0, q);
                    }
                    if ("/firmware.bin".equals(path)) {
                        serveFile(s);
                    } else {
                        serveText(s, 404, "Not Found");
                    }
                }
            } catch (IOException ignored) {
            } finally {
                try {
                    s.close();
                } catch (IOException ignored) {
                }
            }
        }

        private void serveFile(Socket s) throws IOException {
            File f = new File(getFilesDir(), OTA_FW_FILE);
            OutputStream os = s.getOutputStream();
            if (!f.exists()) {
                serveText(s, 404, "firmware not found");
                return;
            }
            long len = f.length();
            String head = "HTTP/1.1 200 OK\r\n"
                    + "Content-Type: application/octet-stream\r\n"
                    + "Content-Length: " + len + "\r\n"
                    + "Connection: close\r\n\r\n";
            os.write(head.getBytes("UTF-8"));
            try (FileInputStream fis = new FileInputStream(f)) {
                byte[] buf = new byte[8192];
                int n;
                while ((n = fis.read(buf)) != -1) {
                    os.write(buf, 0, n);
                }
            }
            os.flush();
            appendLog("OTA: 已向 ESP32 发送固件 " + len + " bytes");
        }

        private void serveText(Socket s, int code, String msg) throws IOException {
            String resp = "HTTP/1.1 " + code + " " + msg + "\r\n"
                    + "Content-Length: " + msg.length() + "\r\n"
                    + "Connection: close\r\n\r\n"
                    + msg;
            s.getOutputStream().write(resp.getBytes("UTF-8"));
        }
    }

    private void stopFwServer() {
        if (mFwServer != null) {
            mFwServer.interrupt();
            try {
                if (mFwServer.mSrv != null) {
                    mFwServer.mSrv.close();
                }
            } catch (IOException ignored) {
            }
            mFwServer = null;
        }
    }

    /* ================= mDNS 服务广播 ================= */

    /**
     * 监听 WiFi/网络变化: Android NsdManager 注册的 mDNS 服务广播的 IP 是注册那一刻的 IP,
     * 手机切换 WiFi / IP 变化后不会自动更新, 必须 unregister 后重新 register。
     */
    private void registerNetworkReceiver() {
        mNetworkReceiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                String action = intent.getAction();
                if (action == null) {
                    return;
                }
                boolean networkChanged = ConnectivityManager.CONNECTIVITY_ACTION.equals(action)
                        || WifiManager.NETWORK_STATE_CHANGED_ACTION.equals(action)
                        || WifiManager.SUPPLICANT_STATE_CHANGED_ACTION.equals(action)
                        || WifiManager.WIFI_STATE_CHANGED_ACTION.equals(action);
                if (!networkChanged) {
                    return;
                }
                /* 延迟等 IP 稳定后再处理 */
                mHandler.postDelayed(() -> {
                    String ip = WifiUtil.getLocalIpAddress(BleServerActivity.this);
                    if (ip == null || ip.isEmpty()) {
                        return; /* WiFi 尚未就绪 */
                    }
                    if (!ip.equals(mLastRegisteredIp)) {
                        appendLog("WiFi IP 变化: " + ip + ", 停止旧 mDNS 服务...");
                        mLastRegisteredIp = ip;
                        stopNsdService();
                        /* 延迟 800ms 等 NsdManager 异步 unregister 完成再重新注册 */
                        mHandler.postDelayed(() -> {
                            appendLog("重新注册 mDNS 服务, ip=" + ip);
                            startNsdService();
                        }, 800);
                    }
                }, 1500);
            }
        };
        IntentFilter filter = new IntentFilter();
        filter.addAction(ConnectivityManager.CONNECTIVITY_ACTION);
        filter.addAction(WifiManager.NETWORK_STATE_CHANGED_ACTION);
        filter.addAction(WifiManager.SUPPLICANT_STATE_CHANGED_ACTION);
        filter.addAction(WifiManager.WIFI_STATE_CHANGED_ACTION);
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                registerReceiver(mNetworkReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
            } else {
                registerReceiver(mNetworkReceiver, filter);
            }
        } catch (Exception e) {
            appendLog("注册网络监听失败: " + e.getMessage());
        }
    }

    private void startNsdService() {
        if (mNsdManager == null) {
            mNsdManager = (NsdManager) getSystemService(Context.NSD_SERVICE);
        }
        if (mNsdManager == null) {
            appendLog("设备不支持 NsdManager(mDNS)");
            return;
        }
        /* 若上一个 listener 尚未清除(stop 未执行), 跳过避免重复注册 */
        if (mNsdListener != null) {
            appendLog("mDNS: 上次 listener 未清除, 跳过重复注册");
            return;
        }
        String curIp = WifiUtil.getLocalIpAddress(this);
        if (curIp != null && !curIp.isEmpty()) {
            mLastRegisteredIp = curIp;
        }
        mNsdListener = new NsdManager.RegistrationListener() {
            @Override
            public void onServiceRegistered(NsdServiceInfo NsdServiceInfo) {
                mNsdRegistered = true;
                appendLog("mDNS 服务注册成功: " + NsdServiceInfo.getServiceName()
                        + "." + NsdServiceInfo.getServiceType()
                        + "  ip=" + mLastRegisteredIp);
            }

            @Override
            public void onRegistrationFailed(NsdServiceInfo serviceInfo, int errorCode) {
                mNsdRegistered = false;
                mNsdListener = null;
                appendLog("mDNS 注册失败, error=" + errorCode);
            }

            @Override
            public void onServiceUnregistered(NsdServiceInfo arg0) {
                appendLog("mDNS 服务已注销, 准备重新注册");
            }

            @Override
            public void onUnregistrationFailed(NsdServiceInfo serviceInfo, int errorCode) {
                appendLog("mDNS 注销失败, error=" + errorCode);
            }
        };

        NsdServiceInfo info = new NsdServiceInfo();
        info.setServiceName(NSD_SERVICE_NAME);
        info.setServiceType(NSD_SERVICE_TYPE);
        info.setPort(SERVER_PORT);
        mNsdManager.registerService(info, NsdManager.PROTOCOL_DNS_SD, mNsdListener);
        appendLog("mDNS 注册中... ip=" + mLastRegisteredIp + " port=" + SERVER_PORT);
    }

    private NsdManager.RegistrationListener mNsdListener;
    private boolean mNsdRegistered = false; /* 当前 mNsdListener 是否已成功注册 */

    private void stopNsdService() {
        if (mNsdManager != null && mNsdListener != null && mNsdRegistered) {
            mNsdRegistered = false;
            final NsdManager.RegistrationListener oldListener = mNsdListener;
            mNsdListener = null; /* 先置空, 防止重入 */
            try {
                mNsdManager.unregisterService(oldListener);
            } catch (Exception e) {
                appendLog("mDNS 注销异常: " + e.getMessage());
            }
        } else {
            mNsdListener = null;
        }
    }

    /* ================= 辅助 ================= */

    private void fillCurrentSsid() {
        try {
            WifiUtil.SSID_INFO info = WifiUtil.getCurrentSsid(this);
            if (info != null && info.ssid != null && !info.ssid.isEmpty()) {
                mSsidEt.setText(info.ssid);
            }
        } catch (Exception ignored) {
        }
    }

    private void appendLog(String msg) {
        runOnUiThread(() -> {
            String line = String.format(Locale.CHINA, "%s %s%n",
                    new java.text.SimpleDateFormat("HH:mm:ss", Locale.CHINA).format(new java.util.Date()), msg);
            mLogBuilder.append(line);
            /* 防止日志无限增长 */
            if (mLogBuilder.length() > 20000) {
                mLogBuilder.delete(0, 5000);
            }
            mLogTv.setText(mLogBuilder.toString());
            mLogScroll.post(() -> mLogScroll.fullScroll(ScrollView.FOCUS_DOWN));
        });
    }
}

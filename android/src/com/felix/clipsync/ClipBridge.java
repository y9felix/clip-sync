package com.felix.clipsync;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.ContentResolver;
import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.Uri;
import android.os.Looper;
import android.system.Os;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;

public final class ClipBridge {
    private static final int MSG_TEXT = 1;
    private static final int MSG_IMAGE = 2;
    private static final int CLIP_MAX = 16777216;
    private static final String SOCK_NAME = "clip_sync";
    private static final String PKG_NAME = "com.felix.clipsync";
    private static final Uri PROVIDER_URI = Uri.parse("content://com.felix.clipsync.provider/clip.png");

    private static final Object LOCK = new Object();
    private static volatile long lastHash;
    private static DataOutputStream clientOut;
    private static Context appCtx;
    private static ClipboardManager clipboard;
    private static int appUid = -1;

    private static long fnv1a(int type, byte[] data) {
        long h = 0xcbf29ce484222325L;
        h ^= (type & 0xffL);
        h *= 0x100000001b3L;
        for (int i = 0; i < data.length; i++) {
            h ^= (data[i] & 0xffL);
            h *= 0x100000001b3L;
        }
        return h;
    }

    private static Context getSystemContext() throws Exception {
        Class<?> atClass = Class.forName("android.app.ActivityThread");
        Method systemMain = atClass.getDeclaredMethod("systemMain");
        Object at = systemMain.invoke(null);
        Method getCtx = atClass.getDeclaredMethod("getSystemContext");
        return (Context) getCtx.invoke(at);
    }

    private static byte[] readAllLimited(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        int total = 0;
        int n;
        while ((n = in.read(buf)) != -1) {
            total += n;
            if (total > CLIP_MAX) {
                return null;
            }
            out.write(buf, 0, n);
        }
        return out.toByteArray();
    }

    private static byte[] readImageAsPng(ContentResolver cr, Uri uri) {
        String mime = cr.getType(uri);
        if (mime == null || !mime.startsWith("image/")) {
            return null;
        }
        try (InputStream in = cr.openInputStream(uri)) {
            if (in == null) {
                return null;
            }
            if ("image/png".equals(mime)) {
                return readAllLimited(in);
            }
            Bitmap bmp = BitmapFactory.decodeStream(in);
            if (bmp == null) {
                return null;
            }
            ByteArrayOutputStream png = new ByteArrayOutputStream();
            boolean ok = bmp.compress(Bitmap.CompressFormat.PNG, 100, png);
            bmp.recycle();
            if (!ok || png.size() == 0 || png.size() > CLIP_MAX) {
                return null;
            }
            return png.toByteArray();
        } catch (Throwable t) {
            return null;
        }
    }

    private static void sendFrame(int type, byte[] data) {
        if (data == null || data.length == 0 || data.length > CLIP_MAX) {
            return;
        }
        long h = fnv1a(type, data);
        synchronized (LOCK) {
            if (h == lastHash || clientOut == null) {
                return;
            }
            try {
                clientOut.writeByte(type);
                clientOut.writeInt(data.length);
                clientOut.write(data);
                clientOut.flush();
                lastHash = h;
            } catch (IOException e) {
                clientOut = null;
            }
        }
    }

    private static void onClipChanged() {
        ClipData clip;
        try {
            clip = clipboard.getPrimaryClip();
        } catch (Throwable t) {
            t.printStackTrace(System.err);
            return;
        }
        if (clip == null || clip.getItemCount() == 0) {
            return;
        }
        ClipData.Item item = clip.getItemAt(0);
        Uri uri = item.getUri();
        if (uri != null) {
            if (PROVIDER_URI.equals(uri)) {
                return;
            }
            byte[] png = readImageAsPng(appCtx.getContentResolver(), uri);
            if (png != null) {
                sendFrame(MSG_IMAGE, png);
                return;
            }
        }
        CharSequence text = item.getText();
        if (text != null && text.length() > 0) {
            byte[] bytes = text.toString().getBytes(StandardCharsets.UTF_8);
            sendFrame(MSG_TEXT, bytes);
        }
    }

    private static void writeProviderImage(byte[] data) throws Exception {
        File cacheDir = new File("/data/data/" + PKG_NAME + "/cache");
        if (!cacheDir.exists()) {
            cacheDir.mkdirs();
            if (appUid >= 0) {
                Os.chown(cacheDir.getAbsolutePath(), appUid, appUid);
            }
            Os.chmod(cacheDir.getAbsolutePath(), 0700);
        }
        File tmp = new File(cacheDir, "clip.png.tmp");
        File dst = new File(cacheDir, "clip.png");
        try (FileOutputStream fos = new FileOutputStream(tmp)) {
            fos.write(data);
        }
        if (appUid >= 0) {
            Os.chown(tmp.getAbsolutePath(), appUid, appUid);
        }
        Os.chmod(tmp.getAbsolutePath(), 0644);
        if (!tmp.renameTo(dst)) {
            throw new IOException("rename failed");
        }
    }

    private static void handleClient(LocalSocket sock) {
        try {
            DataInputStream in = new DataInputStream(sock.getInputStream());
            DataOutputStream out = new DataOutputStream(sock.getOutputStream());
            synchronized (LOCK) {
                clientOut = out;
                lastHash = 0;
            }
            for (;;) {
                int type;
                try {
                    type = in.readUnsignedByte();
                } catch (EOFException e) {
                    break;
                }
                int len = in.readInt();
                if (len <= 0 || len > CLIP_MAX) {
                    break;
                }
                byte[] payload = new byte[len];
                in.readFully(payload);
                long h = fnv1a(type, payload);
                synchronized (LOCK) {
                    if (h == lastHash) {
                        continue;
                    }
                    lastHash = h;
                }
                if (type == MSG_TEXT) {
                    String s = new String(payload, StandardCharsets.UTF_8);
                    clipboard.setPrimaryClip(ClipData.newPlainText("clip-sync", s));
                } else if (type == MSG_IMAGE) {
                    writeProviderImage(payload);
                    clipboard.setPrimaryClip(ClipData.newUri(appCtx.getContentResolver(), "clip-sync", PROVIDER_URI));
                } else {
                    break;
                }
            }
        } catch (Throwable t) {
            t.printStackTrace(System.err);
        } finally {
            synchronized (LOCK) {
                clientOut = null;
            }
            try {
                sock.close();
            } catch (IOException ignored) {
            }
        }
    }

    public static void main(String[] args) throws Exception {
        Looper.prepareMainLooper();
        appCtx = getSystemContext();
        clipboard = (ClipboardManager) appCtx.getSystemService(Context.CLIPBOARD_SERVICE);
        try {
            ApplicationInfo ai = appCtx.getPackageManager().getApplicationInfo(PKG_NAME, 0);
            appUid = ai.uid;
        } catch (Throwable ignored) {
        }
        clipboard.addPrimaryClipChangedListener(ClipBridge::onClipChanged);
        Thread serverThread = new Thread(() -> {
            try (LocalServerSocket server = new LocalServerSocket(SOCK_NAME)) {
                for (;;) {
                    LocalSocket client = server.accept();
                    handleClient(client);
                }
            } catch (IOException e) {
                System.exit(1);
            }
        });
        serverThread.setDaemon(true);
        serverThread.start();
        Looper.loop();
    }
}

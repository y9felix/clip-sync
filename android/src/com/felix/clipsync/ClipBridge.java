package com.felix.clipsync;

import android.content.AttributionSource;
import android.content.ClipData;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.Uri;
import android.os.Binder;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.util.Log;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.nio.charset.StandardCharsets;

public final class ClipBridge {
    private static final String TAG = "ClipBridge";
    private static final int MSG_TEXT = 1;
    private static final int MSG_IMAGE = 2;
    private static final int CLIP_MAX = 16777216;
    private static final String SOCK_NAME = "clip_sync";
    private static final String SHELL_PKG = "com.android.shell";
    private static final Uri PROVIDER_URI = Uri.parse("content://com.felix.clipsync.provider/clip.png");

    private static final Object LOCK = new Object();
    private static volatile long lastHash;
    private static DataOutputStream clientOut;
    private static Object iclipboard;
    private static Object iam;
    private static Method mGetProviderExt;
    private static Method mRemoveProviderExt;
    private static Method mGetClip;
    private static Method mSetClip;
    private static Method mAddListener;
    private static AttributionSource shellAttr;
    private static final IBinder TOKEN = new Binder();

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

    private static void initClipboard() throws Exception {
        shellAttr = new AttributionSource.Builder(2000).setPackageName(SHELL_PKG).build();

        Class<?> smClass = Class.forName("android.os.ServiceManager");
        Method getSvc = smClass.getDeclaredMethod("getService", String.class);

        IBinder clipBinder = (IBinder) getSvc.invoke(null, "clipboard");
        iclipboard = Class.forName("android.content.IClipboard$Stub")
            .getDeclaredMethod("asInterface", IBinder.class).invoke(null, clipBinder);

        IBinder amBinder = (IBinder) getSvc.invoke(null, "activity");
        iam = Class.forName("android.app.IActivityManager$Stub")
            .getDeclaredMethod("asInterface", IBinder.class).invoke(null, amBinder);
        for (Method m : iam.getClass().getMethods()) {
            String name = m.getName();
            if ("getContentProviderExternal".equals(name)) {
                mGetProviderExt = m;
            } else if ("removeContentProviderExternalAsUser".equals(name)) {
                mRemoveProviderExt = m;
            }
        }

        for (Method m : iclipboard.getClass().getMethods()) {
            String name = m.getName();
            if ("getPrimaryClip".equals(name)) {
                mGetClip = m;
            } else if ("setPrimaryClip".equals(name)) {
                mSetClip = m;
            } else if ("addPrimaryClipChangedListener".equals(name)) {
                mAddListener = m;
            }
        }
    }

    private static Object invokeWithPkg(Method m, Object firstArg) throws Exception {
        Class<?>[] pts = m.getParameterTypes();
        Object[] args = new Object[pts.length];
        int idx = 0;
        if (firstArg != null) {
            args[0] = firstArg;
            idx = 1;
        }
        for (int i = idx; i < pts.length; i++) {
            if (pts[i] == String.class) {
                args[i] = SHELL_PKG;
            } else if (pts[i] == int.class) {
                args[i] = 0;
            } else if (pts[i] == boolean.class) {
                args[i] = false;
            }
        }
        return m.invoke(iclipboard, args);
    }

    private static ClipData getPrimaryClip() throws Exception {
        return (ClipData) invokeWithPkg(mGetClip, null);
    }

    private static void setPrimaryClip(ClipData clip) throws Exception {
        invokeWithPkg(mSetClip, clip);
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

    private static Object acquireProvider(String authority) throws Exception {
        Object holder = mGetProviderExt.invoke(iam, authority, 0, TOKEN, TAG);
        if (holder == null) {
            return null;
        }
        return holder.getClass().getField("provider").get(holder);
    }

    private static void releaseProvider(String authority) {
        try {
            if (mRemoveProviderExt != null) {
                mRemoveProviderExt.invoke(iam, authority, TOKEN, 0);
            }
        } catch (Throwable ignored) {
        }
    }

    private static String getProviderType(Object provider, Uri uri) throws Exception {
        for (Method m : provider.getClass().getMethods()) {
            if ("getType".equals(m.getName())) {
                Class<?>[] pts = m.getParameterTypes();
                Object[] args = new Object[pts.length];
                for (int i = 0; i < pts.length; i++) {
                    if (pts[i] == AttributionSource.class) {
                        args[i] = shellAttr;
                    } else if (pts[i] == Uri.class) {
                        args[i] = uri;
                    }
                }
                return (String) m.invoke(provider, args);
            }
        }
        return null;
    }

    private static ParcelFileDescriptor openProviderFile(Object provider, Uri uri, String mode) throws Exception {
        for (Method m : provider.getClass().getMethods()) {
            if ("openFile".equals(m.getName())) {
                Class<?>[] pts = m.getParameterTypes();
                Object[] args = new Object[pts.length];
                for (int i = 0; i < pts.length; i++) {
                    if (pts[i] == AttributionSource.class) {
                        args[i] = shellAttr;
                    } else if (pts[i] == Uri.class) {
                        args[i] = uri;
                    } else if (pts[i] == String.class) {
                        args[i] = mode;
                    }
                }
                return (ParcelFileDescriptor) m.invoke(provider, args);
            }
        }
        return null;
    }

    private static byte[] readImageAsPng(Uri uri) {
        String auth = uri.getAuthority();
        if (auth == null) {
            return null;
        }
        Object provider = null;
        try {
            provider = acquireProvider(auth);
            if (provider == null) {
                return null;
            }
            String mime = getProviderType(provider, uri);
            if (mime == null || !mime.startsWith("image/")) {
                return null;
            }
            try (ParcelFileDescriptor pfd = openProviderFile(provider, uri, "r");
                 InputStream in = new ParcelFileDescriptor.AutoCloseInputStream(pfd)) {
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
            }
        } catch (Throwable t) {
            Log.e(TAG, "readImageAsPng failed", t);
            return null;
        } finally {
            if (provider != null) {
                releaseProvider(auth);
            }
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
                Log.e(TAG, "sendFrame failed", e);
                clientOut = null;
            }
        }
    }

    private static void onClipChanged() {
        ClipData clip;
        try {
            clip = getPrimaryClip();
        } catch (Throwable t) {
            Log.e(TAG, "getPrimaryClip failed", t);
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
            byte[] png = readImageAsPng(uri);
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
        String auth = PROVIDER_URI.getAuthority();
        Object provider = acquireProvider(auth);
        if (provider == null) {
            throw new IOException("acquireProvider returned null");
        }
        try (ParcelFileDescriptor pfd = openProviderFile(provider, PROVIDER_URI, "w");
             OutputStream os = new ParcelFileDescriptor.AutoCloseOutputStream(pfd)) {
            os.write(data);
        } finally {
            releaseProvider(auth);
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
                    setPrimaryClip(ClipData.newPlainText("clip-sync", s));
                } else if (type == MSG_IMAGE) {
                    writeProviderImage(payload);
                    setPrimaryClip(new ClipData("clip-sync", new String[] { "image/png" }, new ClipData.Item(PROVIDER_URI)));
                } else {
                    break;
                }
            }
        } catch (Throwable t) {
            Log.e(TAG, "handleClient failed", t);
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
        initClipboard();
        Binder binder = new Binder() {
            @Override
            protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
                if (code == FIRST_CALL_TRANSACTION) {
                    data.enforceInterface("android.content.IOnPrimaryClipChangedListener");
                    onClipChanged();
                    return true;
                }
                return super.onTransact(code, data, reply, flags);
            }
        };
        Class<?> listenerIf = Class.forName("android.content.IOnPrimaryClipChangedListener");
        Object listener = Proxy.newProxyInstance(ClipBridge.class.getClassLoader(),
            new Class<?>[] { listenerIf }, (proxy, method, margs) -> {
                String name = method.getName();
                if ("asBinder".equals(name)) {
                    return binder;
                }
                if ("dispatchPrimaryClipChanged".equals(name)) {
                    onClipChanged();
                }
                return null;
            });
        invokeWithPkg(mAddListener, listener);
        Thread serverThread = new Thread(() -> {
            try (LocalServerSocket server = new LocalServerSocket(SOCK_NAME)) {
                for (;;) {
                    LocalSocket client = server.accept();
                    handleClient(client);
                }
            } catch (IOException e) {
                Log.e(TAG, "server socket failed", e);
                System.exit(1);
            }
        });
        serverThread.setDaemon(true);
        serverThread.start();
        Looper.loop();
    }
}

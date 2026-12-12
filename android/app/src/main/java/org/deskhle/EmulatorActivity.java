package org.deskhle;

import android.app.Activity;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.concurrent.ConcurrentLinkedQueue;

/** Runs one imported Windows 3.1 program and shows its screen. */
public class EmulatorActivity extends Activity {

    static final String EXTRA_DIR = "dir";
    static final String EXTRA_EXE = "exe";

    private static final int STEP_BUDGET = 2_000_000;

    private final Object lock = new Object();
    /* Keys from the pad wait here for the core thread, so the touchscreen
     * never waits for the emulator to finish a run. */
    private final ConcurrentLinkedQueue<int[]> pendingKeys = new ConcurrentLinkedQueue<>();
    private long core;
    private volatile boolean running;
    private Thread thread;
    private ScreenView view;
    private TextView status;
    private String title = "";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        String dir = getIntent().getStringExtra(EXTRA_DIR);
        String exe = getIntent().getStringExtra(EXTRA_EXE);
        if (dir == null || exe == null) {
            finish();
            return;
        }
        Programs.Entry entry = Programs.read(new File(dir));
        boolean keypad = true;
        float zoom = 0f;
        if (entry != null) {
            if (!entry.exe.equals(exe)) exe = entry.exe;
            keypad = entry.keypad;
            zoom = Programs.zoom(entry.screen);
        }
        title = exe;
        int dot = title.lastIndexOf('.');
        if (dot > 0) title = title.substring(0, dot);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(0xFF15181C);

        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        int pad = Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, 12, getResources().getDisplayMetrics()));
        bar.setPadding(pad, pad / 2, pad, pad / 2);
        bar.setBackgroundColor(0xFF101216);

        TextView label = new TextView(this);
        label.setText(title);
        label.setTextColor(0xFFE8E8E8);
        label.setTypeface(Typeface.DEFAULT_BOLD);
        label.setTextSize(17);
        bar.addView(label, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        status = new TextView(this);
        status.setTextColor(0xFF8FB4D9);
        status.setTextSize(14);
        status.setPadding(pad, 0, 0, 0);
        status.setText("starting...");
        bar.addView(status, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        root.addView(bar, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        view = new ScreenView(this);
        view.setZoom(zoom);
        view.setTouchListener((x, y, buttons) -> {
            synchronized (lock) {
                if (core != 0 && running) Native.mouse(core, x, y, buttons);
            }
        });
        root.addView(view, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));
        if (keypad) addKeyPad(root, pad);

        setContentView(root);
        startEmulator(new File(dir, exe));
    }

    /* A phone has no arrow keys, so this pad sends the keys of a keyboard.
     * Games like Tetris need left/right/up/down and space; menus need the
     * other keys. A real keyboard still works: dispatchKeyEvent sees it. */
    private void addKeyPad(LinearLayout root, int pad) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundColor(0xFF101216);
        box.setPadding(pad / 2, pad / 3, pad / 2, pad / 3);

        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.addView(padButton("Esc", 0x1B, false), keyParams(1f, 0));
        actions.addView(padButton("Tab", 0x09, false), keyParams(1f, pad / 4));
        actions.addView(padButton("Enter", 0x0D, false), keyParams(1f, pad / 4));
        actions.addView(padButton("Space", 0x20, false), keyParams(1.6f, pad / 4));
        box.addView(actions);

        LinearLayout arrows = new LinearLayout(this);
        arrows.setOrientation(LinearLayout.HORIZONTAL);
        arrows.addView(padButton("\u25C0", 0x25, true), keyParams(1f, 0));
        arrows.addView(padButton("\u25B2", 0x26, true), keyParams(1f, pad / 4));
        arrows.addView(padButton("\u25BC", 0x28, true), keyParams(1f, pad / 4));
        arrows.addView(padButton("\u25B6", 0x27, true), keyParams(1f, pad / 4));
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = pad / 4;
        box.addView(arrows, params);

        root.addView(box, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
    }

    private Button padButton(String label, int vk, boolean repeat) {
        PadButton b = new PadButton(label, vk, repeat);
        b.setTextSize(16);
        b.setAllCaps(false);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setMinimumHeight(dp(44));
        b.setPadding(0, 0, 0, 0);
        return b;
    }

    /* One key of the pad. Press on touch down and release on touch up. A
     * repeating key sends key down again while the finger stays, as a held
     * key does on a keyboard. Windows programs only see these messages, so
     * without the repeat a held arrow moves the piece once. */
    private class PadButton extends Button {
        private static final long FIRST_REPEAT_MS = 300;
        private static final long REPEAT_MS = 70;

        private final int vk;
        private final boolean repeat;
        private final Runnable repeatTask = this::repeatKey;
        private boolean held;

        PadButton(String label, int vk, boolean repeat) {
            super(EmulatorActivity.this);
            setText(label);
            this.vk = vk;
            this.repeat = repeat;
            setClickable(true);
        }

        @Override
        public boolean onTouchEvent(MotionEvent e) {
            int action = e.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) {
                if (!held) {
                    held = true;
                    setPressed(true);
                    sendKey(vk, 1);
                    if (repeat) postDelayed(repeatTask, FIRST_REPEAT_MS);
                }
                return true;
            }
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                if (held) {
                    held = false;
                    setPressed(false);
                    removeCallbacks(repeatTask);
                    sendKey(vk, 0);
                }
                if (action == MotionEvent.ACTION_UP) performClick();
                return true;
            }
            return true;
        }

        private void repeatKey() {
            if (!held) return;
            sendKey(vk, 1);
            postDelayed(repeatTask, REPEAT_MS);
        }
    }

    private LinearLayout.LayoutParams keyParams(float weight, int leftMargin) {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.WRAP_CONTENT, weight);
        p.leftMargin = leftMargin;
        return p;
    }

    private int dp(float value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    /* Queue a key for the core thread. The key goes to the program's active
     * window, as a key from a keyboard does on Windows. */
    private void sendKey(int vk, int down) {
        pendingKeys.add(new int[]{vk, down});
    }

    private static byte[] readFile(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream(65536);
            byte[] buf = new byte[32768];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            return out.toByteArray();
        }
    }

    private void startEmulator(File file) {
        byte[] exe;
        try {
            exe = readFile(file);
        } catch (IOException e) {
            status.setText("cannot read " + file.getName() + ": " + e.getMessage());
            return;
        }
        synchronized (lock) {
            core = Native.open(exe);
        }
        if (core == 0) {
            status.setText("not a 16-bit Windows program: " + file.getName());
            return;
        }
        // The program opens its data files by name; they sit next to the EXE.
        File root = file.getParentFile();
        if (root != null) {
            synchronized (lock) {
                Native.setFileRoot(core, root.getAbsolutePath());
            }
        }
        status.setText("");
        running = true;
        thread = new Thread(this::loop, "deskhle-core");
        thread.start();
    }

    private void loop() {
        int[] pixels = new int[640 * 480];
        while (running) {
            int state;
            boolean dirty;
            int w, h;
            synchronized (lock) {
                if (core == 0) break;
                int[] key;
                while ((key = pendingKeys.poll()) != null) Native.key(core, key[0], key[1]);
                state = Native.run(core, STEP_BUDGET);
                dirty = Native.dirty(core) != 0;
                w = Native.width(core);
                h = Native.height(core);
                if (dirty) {
                    if (pixels.length < w * h) pixels = new int[w * h];
                    Native.screen(core, pixels);
                }
            }
            if (dirty) {
                final int[] src = pixels.clone();
                final int fw = w, fh = h;
                runOnUiThread(() -> view.setFrame(src, fw, fh));
            }
            if (state == 2) {
                runOnUiThread(() -> status.setText("program ended"));
                break;
            }
            // Idle means the program waits for input: do not spin.
            if (state == 0 && !dirty) {
                SystemClock.sleep(8);
            }
        }
    }

    /* Hardware keys go to the program's active window, as Windows would send
     * them. A game like Tetris needs the arrow keys and space. */
    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        int vk = mapKey(e.getKeyCode());
        int action = e.getAction();
        if (vk != 0 && (action == KeyEvent.ACTION_DOWN || action == KeyEvent.ACTION_UP)) {
            synchronized (lock) {
                if (core != 0 && running) Native.key(core, vk, action == KeyEvent.ACTION_DOWN ? 1 : 0);
            }
            return true;
        }
        return super.dispatchKeyEvent(e);
    }

    private static int mapKey(int code) {
        switch (code) {
            case KeyEvent.KEYCODE_DPAD_UP: return 0x26;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 0x28;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 0x25;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 0x27;
            case KeyEvent.KEYCODE_SPACE: return 0x20;
            case KeyEvent.KEYCODE_ENTER: return 0x0D;
            case KeyEvent.KEYCODE_ESCAPE: return 0x1B;
            case KeyEvent.KEYCODE_TAB: return 0x09;
            case KeyEvent.KEYCODE_DEL: return 0x08;
            case KeyEvent.KEYCODE_FORWARD_DEL: return 0x2E;
            case KeyEvent.KEYCODE_MOVE_HOME: return 0x24;
            case KeyEvent.KEYCODE_MOVE_END: return 0x23;
            case KeyEvent.KEYCODE_PAGE_UP: return 0x21;
            case KeyEvent.KEYCODE_PAGE_DOWN: return 0x22;
            default: break;
        }
        if (code >= KeyEvent.KEYCODE_F1 && code <= KeyEvent.KEYCODE_F12)
            return 0x70 + (code - KeyEvent.KEYCODE_F1);
        if (code >= KeyEvent.KEYCODE_A && code <= KeyEvent.KEYCODE_Z)
            return 0x41 + (code - KeyEvent.KEYCODE_A);
        if (code >= KeyEvent.KEYCODE_0 && code <= KeyEvent.KEYCODE_9)
            return 0x30 + (code - KeyEvent.KEYCODE_0);
        return 0;
    }

    @Override
    protected void onDestroy() {
        running = false;
        if (thread != null) {
            try {
                thread.join(500);
            } catch (InterruptedException ignored) {
            }
        }
        synchronized (lock) {
            if (core != 0) {
                Native.close(core);
                core = 0;
            }
        }
        super.onDestroy();
    }
}

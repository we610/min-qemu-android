package com.we610.minqemu;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Process;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.nio.charset.StandardCharsets;

/**
 * 纯黑终端：整屏只有黑底白字等宽文本。
 * 没有按钮、没有上电、没有标题栏、没有输入框外观、没有状态栏。
 * 一个 1x1 透明 EditText 只负责拿软键盘焦点，输入逐字节喂给 native。
 */
public class TermActivity extends Activity {

    static { System.loadLibrary("minqemu"); }

    private native void nativeStart();
    private native void nativeFeed(byte[] b);
    private native void nativeStop();

    private TextView  out;
    private ScrollView scroll;
    private EditText  input;
    private boolean   clearing;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        requestWindowFeature(Window.FEATURE_NO_TITLE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN);
        getWindow().getDecorView().setBackgroundColor(Color.BLACK);
        getWindow().setSoftInputMode(
                WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE
              | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);

        /* 输出：黑底、纯白字、等宽、靠底、可滚 */
        out = new TextView(this);
        out.setBackgroundColor(Color.BLACK);
        out.setTextColor(Color.WHITE);
        out.setTypeface(Typeface.MONOSPACE);
        out.setTextSize(14f);
        out.setGravity(Gravity.BOTTOM);
        out.setTextIsSelectable(false);
        out.setPadding(12, 12, 12, 12);

        scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.BLACK);
        scroll.setFillViewport(true);
        scroll.addView(out, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));

        /* 输入：1x1、全透明、光标不可见——屏幕上完全看不到它 */
        input = new EditText(this);
        input.setBackgroundColor(Color.TRANSPARENT);
        input.setTextColor(Color.WHITE);
        input.setCursorVisible(false);
        input.setPadding(0, 0, 0, 0);
        input.setInputType(InputType.TYPE_CLASS_TEXT
                | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD);
        input.setImeOptions(EditorInfo.IME_FLAG_NO_EXTRACT_UI);
        input.setSingleLine(false);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);
        root.addView(scroll, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        root.addView(input, new FrameLayout.LayoutParams(1, 1, Gravity.BOTTOM));
        setContentView(root);

        input.requestFocus();
        input.setOnFocusChangeListener((v, has) -> {
            if (!has) v.post(() -> input.requestFocus());
        });

        input.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
            @Override public void afterTextChanged(Editable s) { }
            @Override
            public void onTextChanged(CharSequence s, int start, int added, int removed) {
                if (clearing) return;
                if (added > 0) {
                    String chunk = s.subSequence(start, start + added).toString();
                    nativeFeed(chunk.getBytes(StandardCharsets.UTF_8));
                }
                clearing = true;
                input.setText("");
                input.setSelection(0);
                clearing = false;
            }
        });

        /* 少数 IME 把回车当 action 而不是插入 \n，补一条 */
        input.setOnEditorActionListener((v, action, ev) -> {
            boolean physicalEnter = ev != null
                    && ev.getAction() == KeyEvent.ACTION_DOWN
                    && ev.getKeyCode() == KeyEvent.KEYCODE_ENTER;
            if (action == EditorInfo.IME_ACTION_DONE
                    || action == EditorInfo.IME_ACTION_GO
                    || action == EditorInfo.IME_ACTION_SEND
                    || physicalEnter) {
                nativeFeed(new byte[]{'\n'});
                return true;
            }
            return false;
        });

        nativeStart();
    }

    /** 由 JNI 的 io_thread 回调（非 UI 线程），所以切回主线程再 append */
    @SuppressWarnings("unused")
    public void appendNative(final String s) {
        runOnUiThread(() -> {
            out.append(s);
            scroll.post(() -> scroll.fullScroll(View.FOCUS_DOWN));
        });
    }

    @Override
    protected void onDestroy() {
        nativeStop();
        super.onDestroy();
        /* guest 是无限轮询线程，直接收掉进程最干净，也避免残留烧 CPU */
        Process.killProcess(Process.myPid());
    }
}

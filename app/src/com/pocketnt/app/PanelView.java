package com.pocketnt.app;

import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.os.SystemClock;
import android.text.InputType;
import android.view.HapticFeedbackConstants;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.VelocityTracker;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.WindowInsets;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.widget.OverScroller;

import java.util.Map;
import java.util.TreeMap;
import java.util.function.IntUnaryOperator;

/**
 * Shows the Windows desktop the session host composes and turns touches and keys into
 * its input events. The desktop is letterboxed into the view; touch coordinates are mapped
 * back into desktop pixels.
 *
 * A tap clicks. A finger that moves scrolls, or drags where there is something to take hold of, such
 * as a title bar, which the host tells; after a long press it always drags, and a long press alone is
 * the right button. Two fingers scroll, and zoom. A mouse, a pen and a keyboard work as on a PC. Text
 * an input method is still composing is drawn at the caret.
 */
final class PanelView extends View {
    private Link link;
    private Runnable touched = () -> { };
    private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF dst = new RectF();
    private final int slop;
    private volatile Bitmap shown;
    private final Rect caret = new Rect(), caretWindow = new Rect();
    private String composing = "";
    private float unit = 1;  // how many of Windows' pixels one at 96 DPI is

    PanelView(Context ctx) {
        super(ctx);
        fling = new OverScroller(ctx);
        slop = ViewConfiguration.get(ctx).getScaledTouchSlop();
        setFocusable(true);
        setFocusableInTouchMode(true);
        setBackgroundColor(Color.BLACK);
    }

    /** Input goes to this link from now on, to a Windows of this DPI. */
    void attach(Link l, int dpi) {
        link = l;
        unit = dpi / 96f;
    }

    /** Runs on each touch of the desktop. */
    void onTouched(Runnable r) {
        touched = r;
    }

    /** Shows this frame; called from the link's thread each time a part of it changed. */
    void show(Bitmap b) {
        shown = b;
        postInvalidateOnAnimation();
    }

    void setCaret(Rect r, Rect window) {
        caret.set(r);
        caretWindow.set(window);
        invalidate();
        removeCallbacks(matchKeyboard);
        postDelayed(matchKeyboard, 250);  // it goes and comes as the focus moves
    }

    @Override
    public WindowInsets onApplyWindowInsets(WindowInsets insets) {
        keyboardHeight = insets.getInsets(WindowInsets.Type.ime()).bottom;
        if (keyboardHeight > 0) keyboardHeight += onKeyboard.applyAsInt(keyboardHeight);
        else onKeyboard.applyAsInt(0);
        if (keyboardWanted && shownKeyboard && keyboardHeight == 0) keyboardWanted = byItself = false;  // swiped away
        shownKeyboard = keyboardHeight > 0;
        invalidate();
        return insets;
    }

    private void setComposing(String s) {
        composing = s;
        invalidate();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        Bitmap b = shown;
        if (b == null) return;
        float scale = zoom * Math.min(getWidth() / (float) b.getWidth(), getHeight() / (float) b.getHeight());
        float w = b.getWidth() * scale, h = b.getHeight() * scale;
        float overX = Math.max(0, (w - getWidth()) / 2f), overY = Math.max(0, (h - getHeight()) / 2f);
        panX = Math.max(-overX, Math.min(overX, panX));
        panY = Math.max(-overY, Math.min(overY, panY));
        float left = (getWidth() - w) / 2f + panX, top = (getHeight() - h) / 2f + panY;
        // Above the soft keyboard, enough of the desktop slides up to keep the caret in sight.
        float below = top + (caret.isEmpty() ? 0 : caret.bottom + 24 * unit) * scale - (getHeight() - keyboardHeight);
        if (keyboardHeight > 0 && below > 0) top -= below;
        dst.set(left, top, left + w, top + h);
        synchronized (b) {
            canvas.drawBitmap(b, null, dst, paint);
        }
        if (!composing.isEmpty()) drawComposing(canvas, scale);
    }

    /** What the input method composes, underlined at the caret, as Windows shows it inline. */
    private void drawComposing(Canvas canvas, float scale) {
        Rect at = caret.isEmpty() ? new Rect(0, 0, 1, (int) (20 * unit)) : caret;
        textPaint.setTextSize(at.height() * 0.8f * scale);
        Paint.FontMetrics m = textPaint.getFontMetrics();
        float w = textPaint.measureText(composing);
        float x = Math.max(dst.left, Math.min(dst.left + at.left * scale, dst.right - w));
        float top = dst.top + at.top * scale, bottom = dst.top + at.bottom * scale;
        textPaint.setColor(Color.WHITE);
        canvas.drawRect(x, top, x + w, bottom, textPaint);
        textPaint.setColor(Color.BLACK);
        canvas.drawText(composing, x, (top + bottom - m.ascent - m.descent) / 2f, textPaint);
        canvas.drawRect(x, bottom - Math.max(1, scale), x + w, bottom, textPaint);
    }

    private float toDesktopX(float x) {
        Bitmap b = shown;
        if (b == null || dst.width() == 0) return x;
        return (x - dst.left) * b.getWidth() / dst.width();
    }

    private float toDesktopY(float y) {
        Bitmap b = shown;
        if (b == null || dst.height() == 0) return y;
        return (y - dst.top) * b.getHeight() / dst.height();
    }

    // ---- Fingers ----

    private enum Doing { NOTHING, WAITING, SCROLLING, DRAGGING, HELD, TWO, ZOOMING }

    private Doing doing = Doing.NOTHING;
    private float downX, downY;    // where the finger went down, in the view
    private float atX, atY;        // the last place, in the view
    private long downTime;
    private float zoom = 1, panX, panY;
    private float span, span0;     // between two fingers
    private float leftX, leftY;    // of a scroll, less than a step, in desktop pixels
    private boolean sideways;
    private int kindX = -1, kindY = -1;
    private boolean kindDrags;
    private float tapX, tapY;
    private long tapTime;
    private VelocityTracker speed;
    private final OverScroller fling;
    private float flungX, flungY;
    private final Runnable longPress = this::onLongPress;
    private final Runnable decide = this::decide;

    /** A line of text is about 18 pixels high and scrolls by a third of a notch. */
    private static final int STEP = 18, STEP_WHEEL = 40;  // of Windows' pixels at 96 DPI

    void setTouchKind(boolean drags, int x, int y) {
        kindDrags = drags;
        kindX = x;
        kindY = y;
        if (doing == Doing.WAITING && Math.hypot(atX - downX, atY - downY) > slop) decide();
    }

    private void onLongPress() {
        if (doing != Doing.WAITING) return;
        doing = Doing.HELD;
        performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
    }

    private void press(float x, float y, int buttons) {
        link.pointer((int) toDesktopX(x), (int) toDesktopY(y), buttons);
    }

    private void startDrag() {
        doing = Doing.DRAGGING;
        removeCallbacks(longPress);
        press(downX, downY, 0);
        press(downX, downY, 1);
        press(atX, atY, 1);
    }

    /** The finger has moved: takes hold of what is there, or scrolls. The host knows which. */
    private void decide() {
        removeCallbacks(decide);
        if (doing != Doing.WAITING || link == null) return;
        boolean known = kindX == (int) toDesktopX(downX) && kindY == (int) toDesktopY(downY);
        if (!known && SystemClock.uptimeMillis() - downTime < 200) {
            postDelayed(decide, 30);
            return;
        }
        removeCallbacks(longPress);
        if (known && kindDrags) {
            startDrag();
            return;
        }
        doing = Doing.SCROLLING;
        sideways = Math.abs(atX - downX) > Math.abs(atY - downY);
        leftX = leftY = 0;
        scroll(atX - downX, atY - downY);
    }

    /** Moves the content along with the finger: the wheel turned away moves it down. */
    private void scroll(float dx, float dy) {
        Bitmap b = shown;
        if (b == null || link == null || dst.width() == 0) return;
        float each = b.getWidth() / dst.width(), step = STEP * unit;
        if (sideways) leftX += dx * each;
        else leftY += dy * each;
        int nx = (int) (leftX / step), ny = (int) (leftY / step);
        leftX -= nx * step;
        leftY -= ny * step;
        if (ny != 0) link.wheel(ny * STEP_WHEEL);
        if (nx != 0) link.wheelSideways(-nx * STEP_WHEEL);
    }

    @Override
    public void computeScroll() {
        if (!fling.computeScrollOffset()) return;
        scroll(fling.getCurrX() - flungX, fling.getCurrY() - flungY);
        flungX = fling.getCurrX();
        flungY = fling.getCurrY();
        postInvalidateOnAnimation();
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (link == null) return true;
        if (e.isFromSource(InputDevice.SOURCE_MOUSE)) return onMouse(e);
        if (e.getToolType(0) == MotionEvent.TOOL_TYPE_STYLUS) return onPen(e);
        if (multiActive) return onMultiGesture(e);
        if (e.getActionMasked() == MotionEvent.ACTION_POINTER_DOWN && e.getPointerCount() >= 3 && zoom <= 1.05f) {
            startMultiGesture(e);
            return true;
        }
        float x = e.getX(), y = e.getY();
        // Not only for a finger that comes: it may have come before there was anything to touch.
        if (speed == null) speed = VelocityTracker.obtain();
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                requestFocus();
                touched.run();
                fling.forceFinished(true);
                speed.clear();
                speed.addMovement(e);
                downX = atX = x;
                downY = atY = y;
                downTime = SystemClock.uptimeMillis();
                doing = Doing.WAITING;
                press(x, y, 0);  // what is there says what a finger does
                postDelayed(longPress, ViewConfiguration.getLongPressTimeout());
                return true;
            case MotionEvent.ACTION_POINTER_DOWN:
                removeCallbacks(longPress);
                removeCallbacks(decide);
                if (doing == Doing.DRAGGING) press(atX, atY, 0);
                doing = Doing.TWO;
                span = span0 = spanOf(e);
                atX = downX = average(e, true);
                atY = downY = average(e, false);
                return true;
            case MotionEvent.ACTION_MOVE:
                speed.addMovement(e);
                if (e.getPointerCount() > 1) {
                    twoFingers(e);
                    return true;
                }
                switch (doing) {
                    case WAITING:
                        atX = x;
                        atY = y;
                        if (Math.hypot(x - downX, y - downY) > slop) decide();
                        return true;
                    case HELD:
                        atX = x;
                        atY = y;
                        if (Math.hypot(x - downX, y - downY) > slop) startDrag();
                        return true;
                    case DRAGGING:
                        press(x, y, 1);
                        break;
                    case SCROLLING:
                        scroll(x - atX, y - atY);
                        break;
                    default:
                        return true;
                }
                atX = x;
                atY = y;
                return true;
            case MotionEvent.ACTION_POINTER_UP:
                if (doing == Doing.TWO && e.getPointerCount() == 2 && e.getEventTime() - downTime < 300)
                    click(downX, downY, 2);  // a tap with two fingers
                if (doing != Doing.SCROLLING) doing = Doing.NOTHING;
                return true;
            case MotionEvent.ACTION_UP:
                removeCallbacks(longPress);
                removeCallbacks(decide);
                switch (doing) {
                    case WAITING:
                        tap(x, y);
                        break;
                    case HELD:
                        click(downX, downY, 2);
                        break;
                    case DRAGGING:
                        press(x, y, 1);
                        press(x, y, 0);
                        break;
                    case SCROLLING:
                        speed.computeCurrentVelocity(1000);
                        flungX = flungY = 0;
                        fling.fling(0, 0, sideways ? (int) speed.getXVelocity() : 0, sideways ? 0 : (int) speed.getYVelocity(),
                                -100000, 100000, -100000, 100000);
                        postInvalidateOnAnimation();
                        break;
                    default:
                }
                doing = Doing.NOTHING;
                return true;
            case MotionEvent.ACTION_CANCEL:
                removeCallbacks(longPress);
                removeCallbacks(decide);
                if (doing == Doing.DRAGGING) press(atX, atY, 0);
                doing = Doing.NOTHING;
                return true;
            default:
                return true;
        }
    }

    private void click(float x, float y, int button) {
        link.click((int) toDesktopX(x), (int) toDesktopY(y), button);
    }

    private void tap(float x, float y) {
        long now = SystemClock.uptimeMillis();
        // The second tap of a double click is where the first was.
        if (now - tapTime < 400 && Math.hypot(x - tapX, y - tapY) < slop * 3) {
            x = tapX;
            y = tapY;
        }
        tapX = x;
        tapY = y;
        tapTime = now;
        click(x, y, 1);
        removeCallbacks(matchKeyboard);
        postDelayed(matchKeyboard, 250);
    }

    /** Fingers apart zoom, together they scroll, or move what is zoomed. */
    private void twoFingers(MotionEvent e) {
        if (doing != Doing.TWO && doing != Doing.ZOOMING && doing != Doing.SCROLLING) return;
        float x = average(e, true), y = average(e, false), now = spanOf(e);
        if (doing == Doing.TWO) {
            if (Math.abs(now - span0) > slop * 2) {
                doing = Doing.ZOOMING;
            } else if (Math.hypot(x - downX, y - downY) > slop) {
                doing = zoom > 1 ? Doing.ZOOMING : Doing.SCROLLING;
                sideways = Math.abs(x - downX) > Math.abs(y - downY);
                leftX = leftY = 0;
            } else {
                return;
            }
            span = now;
        }
        if (doing == Doing.SCROLLING) {
            scroll(x - atX, y - atY);
        } else {
            float before = zoom;
            zoom = Math.max(1, Math.min(5, zoom * now / Math.max(1, span)));
            if (zoom < 1.05f && now < span) zoom = 1;
            // What is between the fingers stays there.
            float fromX = atX - getWidth() / 2f - panX, fromY = atY - getHeight() / 2f - panY;
            panX = x - getWidth() / 2f - fromX * zoom / before;
            panY = y - getHeight() / 2f - fromY * zoom / before;
            invalidate();
        }
        span = now;
        atX = x;
        atY = y;
    }

    private static float spanOf(MotionEvent e) {
        return e.getPointerCount() < 2 ? 1 : (float) Math.hypot(e.getX(0) - e.getX(1), e.getY(0) - e.getY(1));
    }

    private static float average(MotionEvent e, boolean horizontal) {
        return horizontal ? (e.getX(0) + e.getX(1)) / 2 : (e.getY(0) + e.getY(1)) / 2;
    }

    // ---- Multi-finger Windows touchpad gestures (3- and 4-finger) ----

    private static final int VK_TAB = 0x09, VK_SHIFT = 0x10, VK_MENU = 0x12, VK_LWIN = 0x5B;
    private static final int VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28;
    private static final int VK_D = 0x44, VK_S = 0x53, VK_N = 0x4E;

    private boolean multiActive, multiFired, multiMoved;
    private int multiMax;
    private float multiStartX, multiStartY;
    private long multiStartTime;

    private void startMultiGesture(MotionEvent e) {
        removeCallbacks(longPress);
        removeCallbacks(decide);
        if (doing == Doing.DRAGGING) press(atX, atY, 0);
        doing = Doing.NOTHING;
        multiActive = true;
        multiFired = false;
        multiMoved = false;
        multiMax = e.getPointerCount();
        multiStartX = averageAll(e, true);
        multiStartY = averageAll(e, false);
        multiStartTime = SystemClock.uptimeMillis();
    }

    private boolean onMultiGesture(MotionEvent e) {
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_POINTER_DOWN:
                if (e.getPointerCount() > multiMax) {
                    multiMax = e.getPointerCount();
                    if (!multiFired) {
                        multiStartX = averageAll(e, true);
                        multiStartY = averageAll(e, false);
                    }
                }
                return true;
            case MotionEvent.ACTION_MOVE: {
                if (multiFired || e.getPointerCount() < 3) return true;
                float dx = averageAll(e, true) - multiStartX;
                float dy = averageAll(e, false) - multiStartY;
                float dist = (float) Math.hypot(dx, dy);
                if (dist > dp(16)) multiMoved = true;
                if (dist >= dp(48)) {
                    multiFired = true;
                    boolean horiz = Math.abs(dx) > Math.abs(dy);
                    if (multiMax >= 4) {
                        if (horiz) sendChord(VK_LWIN, 0, dx < 0 ? VK_LEFT : VK_RIGHT);
                        else sendChord(VK_LWIN, 0, dy < 0 ? VK_UP : VK_DOWN);
                    } else {
                        if (horiz) sendChord(VK_MENU, dx < 0 ? VK_SHIFT : 0, VK_TAB);
                        else sendChord(VK_LWIN, 0, dy < 0 ? VK_TAB : VK_D);
                    }
                }
                return true;
            }
            case MotionEvent.ACTION_UP:
                if (!multiFired && !multiMoved && SystemClock.uptimeMillis() - multiStartTime < 380) {
                    if (multiMax >= 4) sendChord(VK_LWIN, 0, VK_N);
                    else sendChord(VK_LWIN, 0, VK_S);
                }
                resetMultiGesture();
                return true;
            case MotionEvent.ACTION_CANCEL:
                resetMultiGesture();
                return true;
            default:
                return true;
        }
    }

    private void resetMultiGesture() {
        multiActive = false;
        multiFired = false;
        multiMoved = false;
        multiMax = 0;
        doing = Doing.NOTHING;
    }

    private void sendChord(int mod1, int mod2, int vk) {
        if (link == null) return;
        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
        if (mod1 != 0) link.key(mod1, true);
        if (mod2 != 0) link.key(mod2, true);
        link.key(vk, true);
        link.key(vk, false);
        if (mod2 != 0) link.key(mod2, false);
        if (mod1 != 0) link.key(mod1, false);
    }

    private static float averageAll(MotionEvent e, boolean horizontal) {
        float sum = 0;
        int n = e.getPointerCount();
        for (int i = 0; i < n; i++) sum += horizontal ? e.getX(i) : e.getY(i);
        return sum / Math.max(1, n);
    }

    private float dp(float v) {
        return v * getResources().getDisplayMetrics().density;
    }

    // ---- A pen and a mouse ----

    /** A pen points where it is, and presses when it touches. */
    private boolean onPen(MotionEvent e) {
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            requestFocus();
            touched.run();
        }
        boolean down = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_MOVE;
        boolean second = (e.getButtonState() & MotionEvent.BUTTON_STYLUS_PRIMARY) != 0;
        press(e.getX(), e.getY(), down ? second ? 2 : 1 : 0);
        if (action == MotionEvent.ACTION_UP) {
            tapX = e.getX();
            tapY = e.getY();
            tapTime = SystemClock.uptimeMillis();
            postDelayed(matchKeyboard, 250);
        }
        return true;
    }

    /** A mouse: its buttons are the desktop's, and it is followed while none is down too. */
    private boolean onMouse(MotionEvent e) {
        if (link == null) return true;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            requestFocus();
            touched.run();
        }
        if (action == MotionEvent.ACTION_SCROLL) {
            int up = Math.round(e.getAxisValue(MotionEvent.AXIS_VSCROLL) * 120);
            int right = Math.round(e.getAxisValue(MotionEvent.AXIS_HSCROLL) * 120);
            if (up != 0) link.wheel(up);
            if (right != 0) link.wheelSideways(right);
            return true;
        }
        int pressed = e.getButtonState(), buttons = 0;
        if ((pressed & MotionEvent.BUTTON_PRIMARY) != 0) buttons |= 1;
        if ((pressed & MotionEvent.BUTTON_SECONDARY) != 0) buttons |= 2;
        if ((pressed & MotionEvent.BUTTON_TERTIARY) != 0) buttons |= 4;
        if (action == MotionEvent.ACTION_CANCEL) buttons = 0;
        link.pointer((int) toDesktopX(e.getX()), (int) toDesktopY(e.getY()), buttons);
        return true;
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent e) {
        if (e.isFromSource(InputDevice.SOURCE_MOUSE)) return onMouse(e);
        if (link != null && e.isFromSource(InputDevice.SOURCE_STYLUS) && e.getActionMasked() == MotionEvent.ACTION_HOVER_MOVE) {
            press(e.getX(), e.getY(), 0);
            return true;
        }
        return super.onGenericMotionEvent(e);
    }

    private int pointer = PointerIcon.TYPE_ARROW;

    /** The desktop has no pointer of its own: Android's takes the shape Windows wants. */
    void setPointerShape(int shape) {
        switch (shape) {
            case 0: pointer = PointerIcon.TYPE_NULL; break;
            case 32513: pointer = PointerIcon.TYPE_TEXT; break;
            case 32514:
            case 32650: pointer = PointerIcon.TYPE_WAIT; break;
            case 32515: pointer = PointerIcon.TYPE_CROSSHAIR; break;
            case 32642: pointer = PointerIcon.TYPE_TOP_LEFT_DIAGONAL_DOUBLE_ARROW; break;
            case 32643: pointer = PointerIcon.TYPE_TOP_RIGHT_DIAGONAL_DOUBLE_ARROW; break;
            case 32644: pointer = PointerIcon.TYPE_HORIZONTAL_DOUBLE_ARROW; break;
            case 32645: pointer = PointerIcon.TYPE_VERTICAL_DOUBLE_ARROW; break;
            case 32646: pointer = PointerIcon.TYPE_ALL_SCROLL; break;
            case 32648: pointer = PointerIcon.TYPE_NO_DROP; break;
            case 32649: pointer = PointerIcon.TYPE_HAND; break;
            case 32651: pointer = PointerIcon.TYPE_HELP; break;
            default: pointer = PointerIcon.TYPE_ARROW;
        }
        setPointerIcon(PointerIcon.getSystemIcon(getContext(), pointer));
    }

    @Override
    public PointerIcon onResolvePointerIcon(MotionEvent e, int index) {
        return PointerIcon.getSystemIcon(getContext(), pointer);
    }

    // ---- Keyboard ----

    private boolean keyboardWanted, shownKeyboard;
    private int keyboardHeight;

    private boolean byItself;  // it came up for a text field, and goes with it
    private final Runnable matchKeyboard = this::matchKeyboard;
    private IntUnaryOperator onKeyboard = h -> 0;

    /** Called with the keyboard's height, 0 without one: says how much more is covered above it. */
    void onKeyboard(IntUnaryOperator r) {
        onKeyboard = r;
    }

    void toggleKeyboard() {
        byItself = false;
        showKeyboard(!keyboardWanted);
    }

    private void showKeyboard(boolean show) {
        InputMethodManager imm = getContext().getSystemService(InputMethodManager.class);
        keyboardWanted = show;
        if (show) {
            requestFocus();
            imm.restartInput(this);
            imm.showSoftInput(this, 0);
        } else {
            imm.hideSoftInputFromWindow(getWindowToken(), 0);
        }
    }

    /** The keyboard comes up when the user has touched a text field, and goes when it loses the caret. */
    private void matchKeyboard() {
        Configuration c = getResources().getConfiguration();
        if (c.keyboard == Configuration.KEYBOARD_QWERTY && c.hardKeyboardHidden == Configuration.HARDKEYBOARDHIDDEN_NO) return;
        if (caret.isEmpty()) {
            if (byItself && keyboardWanted) showKeyboard(false);
            byItself = false;
        } else if (!keyboardWanted && SystemClock.uptimeMillis() - tapTime < 2500
                && caretWindow.contains((int) toDesktopX(tapX), (int) toDesktopY(tapY))) {
            byItself = true;
            tapTime = 0;
            showKeyboard(true);
        }
    }

    /** Without a wish for the keyboard a tap on the desktop is only a click. */
    @Override
    public boolean onCheckIsTextEditor() {
        return keyboardWanted;
    }

    @Override
    public InputConnection onCreateInputConnection(EditorInfo out) {
        if (!keyboardWanted) return null;
        out.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE
                | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
        out.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN | EditorInfo.IME_FLAG_NO_EXTRACT_UI
                | EditorInfo.IME_ACTION_NONE;
        return new BaseInputConnection(this, false) {
            // What the keyboard composes (pinyin, word suggestions) is drawn at the caret
            // and sent once the keyboard commits it.
            @Override
            public boolean setComposingText(CharSequence text, int newCursorPosition) {
                setComposing(text.toString());
                return true;
            }

            @Override
            public boolean finishComposingText() {
                String s = composing;
                setComposing("");
                if (!s.isEmpty()) send(s);
                return true;
            }

            @Override
            public boolean commitText(CharSequence text, int newCursorPosition) {
                setComposing("");
                send(text.toString());
                return true;
            }

            private void send(String s) {
                // Return arrives as "\n" from some keyboards; Windows edits want a key press.
                if (latched != 0 && s.length() == 1 && typeKey(s.charAt(0))) return;
                String[] lines = s.split("\n", -1);
                for (int i = 0; i < lines.length; i++) {
                    if (!lines[i].isEmpty()) link.text(lines[i]);
                    if (i < lines.length - 1) link.press(13);
                }
            }

            @Override
            public boolean deleteSurroundingText(int before, int after) {
                if (!composing.isEmpty()) {
                    setComposing("");
                    return true;
                }
                for (int i = 0; i < before; i++) link.press(8);
                for (int i = 0; i < after; i++) link.press(46);
                return true;
            }

            @Override
            public boolean sendKeyEvent(KeyEvent event) {
                if (event.getAction() == KeyEvent.ACTION_DOWN) PanelView.this.onKeyDown(event.getKeyCode(), event);
                if (event.getAction() == KeyEvent.ACTION_UP) PanelView.this.onKeyUp(event.getKeyCode(), event);
                return true;
            }
        };
    }

    private final Map<Integer, Integer> held = new TreeMap<>();  // Android's code and the key that is down

    /**
     * Keys go down and up as they are, so shortcuts and games see them. Windows has a US layout
     * here: a character that layout does not give the key is sent as text.
     */
    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (link == null) return super.onKeyDown(keyCode, event);
        int vk = virtualKey(keyCode), plain = usCharacter(keyCode, false);
        boolean command = event.isCtrlPressed() || event.isMetaPressed()
                || (event.getMetaState() & KeyEvent.META_ALT_LEFT_ON) != 0;
        int ch = event.getUnicodeChar();
        if (ch > 0 && !command && (vk == 0 || plain != 0) && ch != usCharacter(keyCode, event.isShiftPressed())) {
            link.text(new String(Character.toChars(ch)));
            return true;
        }
        if (vk == 0) return super.onKeyDown(keyCode, event);
        held.put(keyCode, vk);
        link.key(vk, true);
        return true;
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        Integer vk = held.remove(keyCode);
        if (vk == null || link == null) return super.onKeyUp(keyCode, event);
        link.key(vk, false);
        return true;
    }

    // ---- Keys that the soft keyboard has not (KeyRow) ----

    static final int SHIFT = 1, CTRL = 2, ALT = 4, WIN = 8;
    private int latched;  // held for the next key
    private Runnable onLatched = () -> { };

    void onLatched(Runnable r) {
        onLatched = r;
    }

    int latched() {
        return latched;
    }

    void latch(int which) {
        latched ^= which;
        onLatched.run();
    }

    /** Presses a key with what is held for it. */
    void press(int vk) {
        if (link == null) return;
        int[][] all = {{CTRL, 0x11}, {ALT, 0x12}, {SHIFT, 0x10}, {WIN, 0x5B}};
        for (int[] m : all) if ((latched & m[0]) != 0) link.key(m[1], true);
        link.press(vk);
        for (int[] m : all) if ((latched & m[0]) != 0) link.key(m[1], false);
        if (latched != 0) {
            latched = 0;
            onLatched.run();
        }
    }

    /** Types a character as the key that has it, so that it can go with Ctrl and the like. */
    private boolean typeKey(char c) {
        int vk = 0;
        if (Character.toUpperCase(c) >= 'A' && Character.toUpperCase(c) <= 'Z') vk = Character.toUpperCase(c);
        else if (c >= '0' && c <= '9') vk = c;
        else if (c == ' ') vk = 0x20;
        else if (c == '\n') vk = 0x0D;
        else if (PLAIN.indexOf(c) >= 0) vk = MARK_KEYS[PLAIN.indexOf(c)];
        if (vk == 0) return false;
        press(vk);
        return true;
    }

    /** The window lost the focus: what was held will not be seen going up. */
    void releaseKeys() {
        for (int vk : held.values()) link.key(vk, false);
        held.clear();
    }

    private static final String PLAIN = ",./;'[]\\-=`", SHIFTED = "<>?:\"{}|_+~";
    private static final int[] MARKS = {
        KeyEvent.KEYCODE_COMMA, KeyEvent.KEYCODE_PERIOD, KeyEvent.KEYCODE_SLASH, KeyEvent.KEYCODE_SEMICOLON,
        KeyEvent.KEYCODE_APOSTROPHE, KeyEvent.KEYCODE_LEFT_BRACKET, KeyEvent.KEYCODE_RIGHT_BRACKET,
        KeyEvent.KEYCODE_BACKSLASH, KeyEvent.KEYCODE_MINUS, KeyEvent.KEYCODE_EQUALS, KeyEvent.KEYCODE_GRAVE,
    };
    private static final int[] MARK_KEYS = {0xBC, 0xBE, 0xBF, 0xBA, 0xDE, 0xDB, 0xDD, 0xDC, 0xBD, 0xBB, 0xC0};

    /** What a key types on a US keyboard, 0 for keys that are not characters. */
    private static int usCharacter(int keyCode, boolean shift) {
        if (keyCode >= KeyEvent.KEYCODE_A && keyCode <= KeyEvent.KEYCODE_Z)
            return (shift ? 'A' : 'a') + keyCode - KeyEvent.KEYCODE_A;
        if (keyCode >= KeyEvent.KEYCODE_0 && keyCode <= KeyEvent.KEYCODE_9)
            return (shift ? ")!@#$%^&*(" : "0123456789").charAt(keyCode - KeyEvent.KEYCODE_0);
        if (keyCode == KeyEvent.KEYCODE_SPACE) return ' ';
        for (int i = 0; i < MARKS.length; i++)
            if (MARKS[i] == keyCode) return (shift ? SHIFTED : PLAIN).charAt(i);
        return 0;
    }

    /** Windows' code of a key, 0 if it has none here. */
    private static int virtualKey(int keyCode) {
        if (keyCode >= KeyEvent.KEYCODE_A && keyCode <= KeyEvent.KEYCODE_Z) return 'A' + keyCode - KeyEvent.KEYCODE_A;
        if (keyCode >= KeyEvent.KEYCODE_0 && keyCode <= KeyEvent.KEYCODE_9) return '0' + keyCode - KeyEvent.KEYCODE_0;
        if (keyCode >= KeyEvent.KEYCODE_F1 && keyCode <= KeyEvent.KEYCODE_F12) return 0x70 + keyCode - KeyEvent.KEYCODE_F1;
        for (int i = 0; i < MARKS.length; i++)
            if (MARKS[i] == keyCode) return MARK_KEYS[i];
        switch (keyCode) {
            case KeyEvent.KEYCODE_DEL: return 0x08;
            case KeyEvent.KEYCODE_TAB: return 0x09;
            case KeyEvent.KEYCODE_NUMPAD_ENTER:
            case KeyEvent.KEYCODE_ENTER: return 0x0D;
            case KeyEvent.KEYCODE_SHIFT_LEFT:
            case KeyEvent.KEYCODE_SHIFT_RIGHT: return 0x10;
            case KeyEvent.KEYCODE_CTRL_LEFT:
            case KeyEvent.KEYCODE_CTRL_RIGHT: return 0x11;
            case KeyEvent.KEYCODE_ALT_LEFT: return 0x12;  // the right one types characters on many layouts
            case KeyEvent.KEYCODE_BREAK: return 0x13;
            case KeyEvent.KEYCODE_ESCAPE: return 0x1B;
            case KeyEvent.KEYCODE_SPACE: return 0x20;
            case KeyEvent.KEYCODE_PAGE_UP: return 0x21;
            case KeyEvent.KEYCODE_PAGE_DOWN: return 0x22;
            case KeyEvent.KEYCODE_MOVE_END: return 0x23;
            case KeyEvent.KEYCODE_MOVE_HOME: return 0x24;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 0x25;
            case KeyEvent.KEYCODE_DPAD_UP: return 0x26;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 0x27;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 0x28;
            case KeyEvent.KEYCODE_SYSRQ: return 0x2C;
            case KeyEvent.KEYCODE_INSERT: return 0x2D;
            case KeyEvent.KEYCODE_FORWARD_DEL: return 0x2E;
            case KeyEvent.KEYCODE_META_LEFT:
            case KeyEvent.KEYCODE_META_RIGHT: return 0x5B;
            case KeyEvent.KEYCODE_MENU: return 0x5D;
            default: return 0;
        }
    }
}

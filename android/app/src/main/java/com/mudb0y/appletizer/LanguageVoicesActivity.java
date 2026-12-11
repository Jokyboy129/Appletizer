package com.mudb0y.appletizer;

import android.app.ActionBar;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.speech.tts.TextToSpeech;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MenuItem;
import android.view.View;
import android.view.ViewGroup;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityNodeInfo.AccessibilityAction;
import android.widget.BaseAdapter;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.List;

/**
 * Voices for a single language, grouped by iOS generation.
 *
 * Tap an installed voice to select it immediately; tap an unavailable voice to
 * download it. TalkBack's Actions rotor provides Play sample, Remove download,
 * and Cancel download without cluttering swipe navigation with extra controls.
 */
public class LanguageVoicesActivity extends Activity {
    static final String EXTRA_LANGUAGE = "language";

    private VoiceStore store;
    private String language;
    private final List<Row> rows = new ArrayList<>();
    private ListView list;
    private VoiceAdapter adapter;
    private TextToSpeech tts;
    private volatile boolean ttsReady;
    private final Runnable refresh = () -> runOnUiThread(this::updateVisibleRows);

    private static final class Row {
        final VoiceStore.Generation header;
        final VoiceStore.Voice voice;

        Row(VoiceStore.Generation header) {
            this.header = header;
            this.voice = null;
        }

        Row(VoiceStore.Voice voice) {
            this.header = null;
            this.voice = voice;
        }
    }

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        store = VoiceStore.get(this);
        language = getIntent().getStringExtra(EXTRA_LANGUAGE);
        if (language == null || language.isEmpty()) {
            finish();
            return;
        }

        setTitle(VoicesActivity.languageName(language));
        ActionBar ab = getActionBar();
        if (ab != null) ab.setDisplayHomeAsUpEnabled(true);

        list = new ListView(this);
        list.setItemsCanFocus(true);
        list.setClipToPadding(false);
        list.setPadding(0, 0, 0, dp(16));
        adapter = new VoiceAdapter();
        list.setAdapter(adapter);
        setContentView(list);

        tts = new TextToSpeech(this, status -> ttsReady = (status == TextToSpeech.SUCCESS), getPackageName());
        rebuild();
    }

    @Override
    protected void onResume() {
        super.onResume();
        DownloadService.addListener(refresh);
        if (rows.isEmpty()) {
            rebuild();
        } else {
            updateVisibleRows();
        }
    }

    @Override
    protected void onPause() {
        DownloadService.removeListener(refresh);
        if (tts != null) tts.stop();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        if (tts != null) tts.shutdown();
        super.onDestroy();
    }

    @Override
    public boolean onOptionsItemSelected(MenuItem item) {
        if (item.getItemId() == android.R.id.home) {
            finish();
            return true;
        }
        return super.onOptionsItemSelected(item);
    }

    private void rebuild() {
        rows.clear();
        List<VoiceStore.Voice> all = store.voices(language);
        VoiceStore.Generation lastGen = null;
        for (VoiceStore.Voice v : all) {
            if (v.gen != lastGen) {
                rows.add(new Row(v.gen));
                lastGen = v.gen;
            }
            rows.add(new Row(v));
        }
        adapter.notifyDataSetChanged();
    }

    private void updateVisibleRows() {
        if (list == null) return;
        VoiceStore.Voice def = store.best(language);
        for (int i = 0; i < list.getChildCount(); i++) {
            View child = list.getChildAt(i);
            Object tag = child.getTag();
            if (child instanceof LinearLayout && tag instanceof VoiceHolder) {
                VoiceHolder h = (VoiceHolder) tag;
                if (h.voice != null) {
                    bindVoiceView((LinearLayout) child, h, h.voice, def);
                }
            }
        }
    }

    private boolean busy(VoiceStore.Pack p) {
        DownloadService.State s = p == null ? null : DownloadService.state(p);
        return s != null && s.phase != DownloadService.Phase.FAILED;
    }

    private String rowTitle(VoiceStore.Voice v) {
        if (v.gen == VoiceStore.KONA) return v.name;
        return getString(R.string.voice_name_footprint, v.name, getString(VoicesActivity.footprintLabel(v.footprint)));
    }

    private String spokenTitle(VoiceStore.Voice v) {
        if (v.gen == VoiceStore.KONA) {
            return getString(R.string.voice_title_kona, v.name, getString(v.gen.era));
        }
        return getString(R.string.voice_title, v.name, getString(v.gen.era),
                getString(VoicesActivity.footprintLabel(v.footprint)));
    }

    private String statusLine(VoiceStore.Voice v, boolean isDefault) {
        DownloadService.State s = v.pack == null ? null : DownloadService.state(v.pack);
        StringBuilder b = new StringBuilder();
        if (isDefault && !busy(v.pack)) {
            b.append(getString(R.string.state_selected)).append(" · ");
        }
        if (v.pack == null) {
            b.append(getString(R.string.state_builtin));
        } else if (s != null && s.phase == DownloadService.Phase.FAILED) {
            b.append(getString(R.string.state_failed, s.error));
        } else if (s != null && s.phase == DownloadService.Phase.INSTALLING) {
            b.append(getString(R.string.state_installing));
        } else if (s != null) {
            b.append(getString(R.string.state_downloading, s.percent));
        } else if (v.installed()) {
            b.append(getString(R.string.state_downloaded));
        } else {
            b.append(getString(R.string.state_available, v.pack.megabytes()));
            if (v.pack.folders.length > 1) {
                b.append(" · ").append(getString(R.string.state_paired,
                        getString("premium".equals(v.footprint)
                                ? R.string.footprint_compact : R.string.footprint_premium)));
            }
        }
        return b.toString();
    }

    private void onVoiceTap(View host, VoiceStore.Voice v) {
        VoiceStore.Pack p = v.pack;
        if (busy(p)) {
            host.announceForAccessibility(statusLine(v, false));
            return;
        }
        if (v.installed()) {
            if (tts != null) tts.stop();
            store.setDefault(v);
            updateVisibleRows();
            host.announceForAccessibility(getString(R.string.announced_selected, spokenTitle(v)));
            return;
        }
        if (p != null) {
            startForegroundService(new Intent(this, DownloadService.class)
                    .putExtra(DownloadService.EXTRA_PACK, p.key()));
            host.announceForAccessibility(getString(R.string.announced_downloading, spokenTitle(v), p.megabytes()));
        }
    }

    private void hear(VoiceStore.Voice v) {
        if (!ttsReady || tts == null || !v.installed()) return;
        tts.setLanguage(v.locale());
        Bundle params = new Bundle();
        params.putString(AppletizerTtsService.EXTRA_SAMPLE_VOICE, v.id());
        tts.speak(v.sampleText(), TextToSpeech.QUEUE_FLUSH, params, "sample-" + v.id());
    }

    private void cancelDownload(VoiceStore.Pack p) {
        if (p == null) return;
        startService(new Intent(this, DownloadService.class)
                .setAction(DownloadService.ACTION_CANCEL)
                .putExtra(DownloadService.EXTRA_PACK, p.key()));
    }

    private void confirmRemove(VoiceStore.Voice v) {
        VoiceStore.Pack p = v.pack;
        if (p == null) return;
        String message = p.folders.length > 1
                ? getString(R.string.remove_confirm_message_paired,
                        getString("premium".equals(v.footprint)
                                ? R.string.footprint_compact : R.string.footprint_premium))
                : getString(R.string.remove_confirm_message);
        new AlertDialog.Builder(this)
                .setTitle(getString(R.string.remove_confirm_title, spokenTitle(v)))
                .setMessage(message)
                .setPositiveButton(R.string.remove_confirm_ok, (d, which) -> {
                    AppletizerTtsService.evict(p);
                    VoiceStore.deleteTree(store.packDir(p));
                    updateVisibleRows();
                    getWindow().getDecorView().announceForAccessibility(
                            getString(R.string.announced_removed, spokenTitle(v)));
                })
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private void showContextMenu(VoiceStore.Voice v) {
        List<String> labels = new ArrayList<>();
        List<Runnable> actions = new ArrayList<>();
        VoiceStore.Pack p = v.pack;
        if (v.installed() && !busy(p)) {
            labels.add(getString(R.string.action_sample));
            actions.add(() -> hear(v));
            if (p != null) {
                labels.add(getString(R.string.action_remove));
                actions.add(() -> confirmRemove(v));
            }
        } else if (busy(p)) {
            labels.add(getString(R.string.action_cancel_download));
            actions.add(() -> cancelDownload(p));
        }
        if (labels.isEmpty()) return;
        new AlertDialog.Builder(this)
                .setTitle(spokenTitle(v))
                .setItems(labels.toArray(new String[0]), (d, which) -> actions.get(which).run())
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private int selectableBackgroundRes() {
        TypedValue tv = new TypedValue();
        getTheme().resolveAttribute(android.R.attr.selectableItemBackground, tv, true);
        return tv.resourceId;
    }

    private final class VoiceAdapter extends BaseAdapter {
        private static final int TYPE_HEADER = 0;
        private static final int TYPE_VOICE = 1;

        @Override
        public boolean hasStableIds() {
            return true;
        }

        @Override
        public int getViewTypeCount() {
            return 2;
        }

        @Override
        public int getItemViewType(int position) {
            return rows.get(position).header != null ? TYPE_HEADER : TYPE_VOICE;
        }

        @Override
        public boolean areAllItemsEnabled() {
            return false;
        }

        @Override
        public boolean isEnabled(int position) {
            return rows.get(position).voice != null;
        }

        @Override
        public int getCount() {
            return rows.size();
        }

        @Override
        public Object getItem(int position) {
            return rows.get(position);
        }

        @Override
        public long getItemId(int position) {
            Row r = rows.get(position);
            if (r.header != null) return 0x100000000L | (r.header.id.hashCode() & 0xFFFFFFFFL);
            return r.voice.id().hashCode() & 0xFFFFFFFFL;
        }

        @Override
        public View getView(int position, View convertView, ViewGroup parent) {
            Row row = rows.get(position);
            if (row.header != null) {
                TextView tv = convertView instanceof TextView
                        ? (TextView) convertView
                        : createHeaderView();
                tv.setText(row.header.era);
                return tv;
            }

            VoiceHolder h;
            LinearLayout root;
            if (convertView instanceof LinearLayout && convertView.getTag() instanceof VoiceHolder) {
                root = (LinearLayout) convertView;
                h = (VoiceHolder) root.getTag();
            } else {
                root = new LinearLayout(LanguageVoicesActivity.this);
                root.setOrientation(LinearLayout.HORIZONTAL);
                root.setGravity(Gravity.CENTER_VERTICAL);
                root.setMinimumHeight(dp(58));
                root.setPadding(dp(16), dp(12), dp(16), dp(12));
                root.setBackgroundResource(selectableBackgroundRes());
                root.setClickable(true);
                root.setFocusable(true);

                LinearLayout col = new LinearLayout(LanguageVoicesActivity.this);
                col.setOrientation(LinearLayout.VERTICAL);
                col.setLayoutParams(new LinearLayout.LayoutParams(
                        0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                TextView title = new TextView(LanguageVoicesActivity.this);
                title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);

                TextView sub = new TextView(LanguageVoicesActivity.this);
                sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
                sub.setAlpha(0.75f);

                col.addView(title);
                col.addView(sub);

                TextView badge = new TextView(LanguageVoicesActivity.this);
                badge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
                badge.setPadding(dp(12), 0, 0, 0);
                badge.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);

                root.addView(col);
                root.addView(badge);

                h = new VoiceHolder(title, sub, badge);
                root.setTag(h);
                root.setOnClickListener(view -> {
                    if (h.voice != null) onVoiceTap(view, h.voice);
                });
                root.setOnLongClickListener(view -> {
                    if (h.voice != null) showContextMenu(h.voice);
                    return true;
                });
                root.setAccessibilityDelegate(new View.AccessibilityDelegate() {
                    @Override
                    public void onInitializeAccessibilityNodeInfo(View host, AccessibilityNodeInfo info) {
                        super.onInitializeAccessibilityNodeInfo(host, info);
                        VoiceStore.Voice v = h.voice;
                        if (v == null) return;
                        VoiceStore.Voice def = store.best(language);
                        boolean isDefault = def != null && def.id().equals(v.id());
                        boolean isBusy = busy(v.pack);
                        boolean isInstalled = v.installed();
                        DownloadService.State state = v.pack == null ? null : DownloadService.state(v.pack);
                        boolean isFailed = state != null && state.phase == DownloadService.Phase.FAILED;
                        info.setSelected(isDefault);
                        if (isInstalled && !isBusy) {
                            if (!isDefault) {
                                info.addAction(new AccessibilityAction(
                                        AccessibilityNodeInfo.ACTION_CLICK,
                                        getString(R.string.a11y_action_select)));
                            }
                            info.addAction(new AccessibilityAction(
                                    R.id.action_sample,
                                    getString(R.string.action_sample)));
                            if (v.pack != null) {
                                info.addAction(new AccessibilityAction(
                                        R.id.action_remove,
                                        getString(R.string.action_remove)));
                            }
                        } else if (isBusy) {
                            info.addAction(new AccessibilityAction(
                                    R.id.action_cancel_download,
                                    getString(R.string.action_cancel_download)));
                        } else if (v.pack != null) {
                            info.addAction(new AccessibilityAction(
                                    AccessibilityNodeInfo.ACTION_CLICK,
                                    getString(isFailed ? R.string.a11y_action_retry : R.string.a11y_action_download)));
                        }
                    }

                    @Override
                    public boolean performAccessibilityAction(View host, int action, Bundle args) {
                        VoiceStore.Voice v = h.voice;
                        if (v == null) return super.performAccessibilityAction(host, action, args);
                        if (action == R.id.action_sample) {
                            hear(v);
                            return true;
                        }
                        if (action == R.id.action_remove) {
                            confirmRemove(v);
                            return true;
                        }
                        if (action == R.id.action_cancel_download) {
                            cancelDownload(v.pack);
                            return true;
                        }
                        return super.performAccessibilityAction(host, action, args);
                    }
                });
            }

            bindVoiceView(root, h, row.voice, store.best(language));
            return root;
        }

        private TextView createHeaderView() {
            TextView tv = new TextView(LanguageVoicesActivity.this);
            tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
            tv.setTypeface(null, Typeface.BOLD);
            tv.setPadding(dp(16), dp(18), dp(16), dp(6));
            tv.setAlpha(0.7f);
            tv.setFocusable(false);
            tv.setClickable(false);
            if (Build.VERSION.SDK_INT >= 28) {
                tv.setAccessibilityHeading(true);
            }
            return tv;
        }
    }

    private void bindVoiceView(LinearLayout root, VoiceHolder h, VoiceStore.Voice v, VoiceStore.Voice def) {
        h.voice = v;
        boolean isDefault = def != null && def.id().equals(v.id());
        boolean isBusy = busy(v.pack);
        boolean isInstalled = v.installed();

        String newTitle = rowTitle(v);
        if (!newTitle.contentEquals(h.title.getText())) {
            h.title.setText(newTitle);
        }
        int wantStyle = isDefault ? Typeface.BOLD : Typeface.NORMAL;
        if (h.title.getTypeface() == null || h.title.getTypeface().getStyle() != wantStyle) {
            h.title.setTypeface(null, wantStyle);
        }
        String newSub = statusLine(v, isDefault);
        if (!newSub.contentEquals(h.sub.getText())) {
            h.sub.setText(newSub);
        }

        String wantBadge;
        int wantColor;
        if (isDefault && !isBusy) {
            wantBadge = "\u2713";
            wantColor = Color.parseColor("#1B5E20");
        } else if (isBusy) {
            wantBadge = "\u2026";
            wantColor = Color.DKGRAY;
        } else if (!isInstalled) {
            wantBadge = "\u2193";
            wantColor = Color.DKGRAY;
        } else {
            wantBadge = "";
            wantColor = Color.DKGRAY;
        }
        if (!wantBadge.contentEquals(h.badge.getText())) {
            h.badge.setText(wantBadge);
        }
        h.badge.setTextColor(wantColor);
        if (root.isSelected() != isDefault) {
            root.setSelected(isDefault);
        }
    }

    private static final class VoiceHolder {
        final TextView title;
        final TextView sub;
        final TextView badge;
        VoiceStore.Voice voice;

        VoiceHolder(TextView title, TextView sub, TextView badge) {
            this.title = title;
            this.sub = sub;
            this.badge = badge;
        }
    }
}

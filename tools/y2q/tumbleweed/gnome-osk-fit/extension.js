// SPDX-License-Identifier: GPL-2.0-or-later
import Clutter from 'gi://Clutter';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Keyboard from 'resource:///org/gnome/shell/ui/keyboard.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

function getActualKeyboardHeight(kbd) {
    const kbBox = Main.layoutManager.keyboardBox;
    const boxH = kbBox ? kbBox.height : 0;
    const allocH = kbd.allocation ? kbd.allocation.get_height() : 0;
    return Math.ceil(Math.max(kbd.height, boxH, allocH));
}

export default class Y2qOskFitExtension extends Extension {
    enable() {
        const proto = Keyboard.Keyboard.prototype;
        this._origRelayout = proto._relayout;
        this._origAnimateShow = proto._animateShow;
        this._origAnimateShowComplete = proto._animateShowComplete;
        this._origAnimateHide = proto._animateHide;
        this._origGestureProgress = proto.gestureProgress;

        proto._relayout = function () {
            const monitor = Main.layoutManager.keyboardMonitor;
            if (!monitor)
                return;

            this.width = monitor.width;

            /* Clear explicit height first so get_preferred_height measures real children */
            this.height = -1;
            const [minHeight] = this.get_preferred_height(monitor.width);

            let targetHeight;
            if (monitor.width > monitor.height)
                targetHeight = Math.round(monitor.height * 0.42);
            else
                targetHeight = Math.round(monitor.height / 4);

            const maxCap = Math.round(monitor.height * 0.55);
            this.height = Math.max(Math.ceil(minHeight), Math.min(targetHeight, maxCap));

            const kbBox = Main.layoutManager.keyboardBox;
            if (kbBox) {
                kbBox.set_position(monitor.x, monitor.y + monitor.height);
                kbBox.set_size(monitor.width, -1);
            }

            if (this._keyboardVisible)
                this.translation_y = -getActualKeyboardHeight(this);

            console.log(`[y2q-osk-fit] relayout mon=${monitor.width}x${monitor.height} minH=${Math.ceil(minHeight)} setH=${this.height} boxY=${kbBox?.y} boxH=${kbBox?.height}`);
        };

        proto._animateShow = function () {
            global.compositor.disable_unredirect();

            if (this._focusWindow)
                this._animateWindow(this._focusWindow, true);

            Main.layoutManager.keyboardBox.show();
            const targetH = getActualKeyboardHeight(this);
            this.ease({
                translation_y: -targetH,
                opacity: 255,
                duration: Keyboard.KEYBOARD_ANIMATION_TIME,
                mode: Clutter.AnimationMode.EASE_OUT_QUAD,
                onComplete: () => {
                    this._animateShowComplete();
                },
            });
            this._keyboardVisible = true;
            this.emit('visibility-changed');
        };

        proto._animateShowComplete = function () {
            const keyboardBox = Main.layoutManager.keyboardBox;
            const syncPos = () => {
                if (this._keyboardVisible)
                    this.translation_y = -getActualKeyboardHeight(this);
            };
            syncPos();
            if (this._keyboardHeightNotifyId)
                keyboardBox.disconnect(this._keyboardHeightNotifyId);
            this._keyboardHeightNotifyId = keyboardBox.connect('notify::height', syncPos);
            if (this._y2qSelfAllocId)
                this.disconnect(this._y2qSelfAllocId);
            this._y2qSelfAllocId = this.connect('notify::allocation', syncPos);
        };

        proto._animateHide = function () {
            if (this._y2qSelfAllocId) {
                this.disconnect(this._y2qSelfAllocId);
                this._y2qSelfAllocId = 0;
            }
            return Y2qOskFitExtension._origAnimateHideRef.call(this);
        };
        Y2qOskFitExtension._origAnimateHideRef = this._origAnimateHide;

        proto.gestureProgress = function (delta) {
            this._gestureInProgress = true;
            Main.layoutManager.keyboardBox.show();
            const h = Math.max(1, getActualKeyboardHeight(this));
            const progress = Math.min(delta, h) / h;
            this.translation_y = -h * progress;
            if (this._focusWindow) {
                const windowActor = this._focusWindow.get_compositor_private();
                if (windowActor && this._focusWindowStartY !== null)
                    windowActor.y = this._focusWindowStartY - (h * progress);
            }
        };

        const kbd = Main.keyboard?.keyboardActor;
        if (kbd)
            kbd._relayout();
    }

    disable() {
        const kbd = Main.keyboard?.keyboardActor;
        if (kbd && kbd._y2qSelfAllocId) {
            kbd.disconnect(kbd._y2qSelfAllocId);
            kbd._y2qSelfAllocId = 0;
        }
        const proto = Keyboard.Keyboard.prototype;
        if (this._origRelayout)
            proto._relayout = this._origRelayout;
        if (this._origAnimateShow)
            proto._animateShow = this._origAnimateShow;
        if (this._origAnimateShowComplete)
            proto._animateShowComplete = this._origAnimateShowComplete;
        if (this._origAnimateHide)
            proto._animateHide = this._origAnimateHide;
        if (this._origGestureProgress)
            proto.gestureProgress = this._origGestureProgress;
        if (kbd)
            kbd._relayout();
    }
}

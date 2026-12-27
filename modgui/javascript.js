/* Copyright (C) 2026 Robert Amstadt
 * SPDX-License-Identifier: GPL-3.0-only
 */
/* ===========================================================================
   USB Aux Out - modgui behaviour

   Every port this follows is an OUTPUT control port. mod-ui has no declarative
   widget for those: modgui:monitoredOutputs makes it issue monitor_output to
   mod-host and forward the values here, and setOutputPortValue only calls
   triggerJS. So this file is the whole route from the engine to the lamps and
   readouts - without it the face stays unlit, with nothing logged anywhere.

   State lives on event.data, not in closure variables: mod-ui caches one
   compiled callback per plugin and shares it across instances, so closure
   state would leak between two USB Aux Outs on the same pedalboard - and a
   second instance is exactly the case the Duplicate state exists for.
   event.data is per instance.
   =========================================================================== */

function (event, funcs) {

    /* Values on aux1_status / aux2_status. A COPY of the scale points in
       usb_aux.ttl and of the STATUS_* values in usb_aux.c; change one, change
       all three. */
    var NO_DEVICE = 0;
    var RUNNING   = 1;
    var FAILED    = 2;
    var DUPLICATE = 3;

    var BUSES = ['aux1', 'aux2'];

    var data = event.data;

    if (!data.initialised) {
        data.initialised = true;
        data.status = [null, null];
        data.ppm = [0, 0];
        data.glitches = null;
    }

    function busOf(symbol, suffix) {
        for (var i = 0; i < BUSES.length; i++) {
            if (symbol === BUSES[i] + suffix) {
                return i;
            }
        }
        return -1;
    }

    /* The readout says what the lamp means in words, and while the bus is
       running it shows the drift correction instead - the one number worth
       glancing at once the interface is up. */
    function showReadout(bus) {
        var text;
        switch (data.status[bus]) {
        case RUNNING:
            var ppm = data.ppm[bus];
            text = (ppm > 0 ? '+' : '') + ppm + ' ppm';
            break;
        case FAILED:
            text = 'failed';
            break;
        case DUPLICATE:
            text = 'duplicate';
            break;
        default:
            text = 'no device';
            break;
        }
        event.icon.find('[mod-role=ua-' + BUSES[bus] + '-readout]').text(text);
    }

    function showStatus(bus, status) {
        if (status === data.status[bus]) {
            return;
        }
        data.status[bus] = status;

        var lamp = event.icon.find('[mod-role=ua-' + BUSES[bus] + '-lamp]');
        lamp.toggleClass('ua-running', status === RUNNING);
        lamp.toggleClass('ua-failed', status === FAILED);
        lamp.toggleClass('ua-duplicate', status === DUPLICATE);
        showReadout(bus);
    }

    function showPpm(bus, ppm) {
        if (ppm === data.ppm[bus]) {
            return;
        }
        data.ppm[bus] = ppm;
        if (data.status[bus] === RUNNING) {
            showReadout(bus);
        }
    }

    function showGlitches(n) {
        if (n === data.glitches) {
            return;
        }
        data.glitches = n;

        var el = event.icon.find('[mod-role=ua-glitches]');
        el.text(n === 1 ? '1 glitch' : n + ' glitches');
        el.toggleClass('ua-warn', n > 0);
    }

    function handle(symbol, value) {
        var n = Math.round(value);
        var bus = busOf(symbol, '_status');
        if (bus >= 0) {
            showStatus(bus, n);
            return;
        }
        bus = busOf(symbol, '_ppm');
        if (bus >= 0) {
            showPpm(bus, n);
            return;
        }
        if (symbol === 'glitches') {
            showGlitches(n);
        }
    }

    if (event.type === 'start') {
        /* The opening sweep reports every port's current value. Applied even
           though a freshly loaded pedalboard normally reads all zeros, so the
           face starts in a defined state instead of the markup's placeholders. */
        var ports = event.ports || {};
        for (var i in ports) {
            handle(ports[i].symbol, ports[i].value);
        }
        for (var b = 0; b < BUSES.length; b++) {
            if (data.status[b] === null) {
                showStatus(b, NO_DEVICE);
            }
        }
        if (data.glitches === null) {
            showGlitches(0);
        }
        return;
    }

    if (event.type !== 'change') {
        return;
    }

    /* Patch-parameter changes arrive with a uri instead of a symbol. */
    if (typeof event.symbol !== 'string') {
        return;
    }

    handle(event.symbol, event.value);
}

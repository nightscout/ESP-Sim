/*
 * The simulated Tandem pump's cartridge change: change cartridge mode, the
 * check of the new cartridge, filling the tubing and filling the cannula,
 * each with its messages on the CONTROL_STREAM characteristic. Follows
 * faketandem's pkg/handler/cartridge.go, fill_tubing.go and procedures.go,
 * and pkg/state/cartridge.go and workflow.go.
 *
 * faketandem times the steps with timers of their own; here they fall due
 * at a tick, so up to a second late. The user's part (the cartridge going
 * in, the button held to fill the tubing) comes from the control panel.
 * None of it survives a restart.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>

#include "tandem_internal.h"

#define READY_MS 5000         /* the plunger drawing back, before the old cartridge can come out */
#define DETECT_STEP_MS 600    /* the new cartridge is checked in five steps, three seconds in all */
#define DETECT_STEPS 5
#define FILL_MAX_SECONDS 60.0 /* the pump lets the button go by itself */
#define FILL_TUBING_UNITS_PER_SECOND 0.5
#define FILL_CANNULA_UNITS_PER_SECOND 0.05
#define RESERVOIR_MAX 300.0

/* What LoadStatusResponse calls the steps. */
enum { LOAD_CHANGE_CARTRIDGE, LOAD_CARTRIDGE, LOAD_PRIME_TUBING, LOAD_PRIME_CANNULA };
enum { PRIME_TUBING_FILLING = 1, PRIME_TUBING_CAN_EXIT = 2 };

/* Stream messages go to a paired phone only, under the transaction id of
 * the request that began the step. */
static void stream(tandem_t *p, td_msg_t msg, uint8_t tx_id, uint16_t state)
{
    if (!p->authenticated) {
        return;
    }
    uint8_t cargo[2];
    td_put_u16(cargo, state);
    td_send(p, msg, tx_id, cargo, td_msg_table[msg].size);
}

static void load_status(tandem_t *p, const td_request_t *rq)
{
    const td_cartridge_t *c = &p->cartridge;
    td_load_status_response_t m = {0};
    if (c->workflow == TD_WORKFLOW_CHANGE_CARTRIDGE) {
        m = (td_load_status_response_t){1, LOAD_CHANGE_CARTRIDGE, 0};
    } else if (c->workflow == TD_WORKFLOW_FILL_TUBING) {
        m = (td_load_status_response_t){1, LOAD_PRIME_TUBING,
                                        c->fill_button_down ? PRIME_TUBING_FILLING : PRIME_TUBING_CAN_EXIT};
    } else if (c->detecting || c->loaded) {
        m = (td_load_status_response_t){1, LOAD_CARTRIDGE, 0};
    } else if (c->cannula_filling) {
        m = (td_load_status_response_t){1, LOAD_PRIME_CANNULA, 0};
    }
    uint8_t cargo[TD_SIZE_LOAD_STATUS_RESPONSE];
    td_reply(p, rq, TD_LOAD_STATUS_RESPONSE, cargo, td_load_status_response_encode(&m, cargo));
}

/* ---- changing the cartridge ---------------------------------------------------------------- */

/* Only with delivery suspended, and not while a new cartridge waits for its
 * tubing to be filled. */
static void enter_change_cartridge_mode(tandem_t *p, const td_request_t *rq)
{
    td_cartridge_t *c = &p->cartridge;
    if (c->workflow != TD_WORKFLOW_NONE || !p->st.suspended || c->detecting || c->loaded) {
        td_reply_status(p, rq, TD_ENTER_CHANGE_CARTRIDGE_MODE_RESPONSE, 1);
        return;
    }
    c->workflow = TD_WORKFLOW_CHANGE_CARTRIDGE;
    c->change_tx_id = rq->tx_id;
    c->ready_to_change = false;
    c->inserted_units = 0;
    c->detect_at_ms = 0;
    c->ready_at_ms = td_now(p) + READY_MS;
    td_reply_status(p, rq, TD_ENTER_CHANGE_CARTRIDGE_MODE_RESPONSE, 0);
    stream(p, TD_ENTER_CHANGE_CARTRIDGE_MODE_STATE_STREAM_RESPONSE, rq->tx_id, 0); /* drawing back */
}

bool tandem_cartridge_ready(tandem_t *p)
{
    td_cartridge_t *c = &p->cartridge;
    c->ready_at_ms = 0;
    if (c->workflow != TD_WORKFLOW_CHANGE_CARTRIDGE) {
        return false;
    }
    c->ready_to_change = true;
    stream(p, TD_ENTER_CHANGE_CARTRIDGE_MODE_STATE_STREAM_RESPONSE, c->change_tx_id, 2); /* ready to change */
    return true;
}

bool tandem_cartridge_insert(tandem_t *p, double units)
{
    td_cartridge_t *c = &p->cartridge;
    if (c->workflow != TD_WORKFLOW_CHANGE_CARTRIDGE || !c->ready_to_change || c->detecting || c->loaded ||
        !(units > 0) || units > RESERVOIR_MAX) {
        return false;
    }
    c->inserted_units = units;
    return true;
}

/* Leaving change cartridge mode has the pump check what is in it now. */
static void exit_change_cartridge_mode(tandem_t *p, const td_request_t *rq)
{
    td_cartridge_t *c = &p->cartridge;
    if (c->workflow != TD_WORKFLOW_CHANGE_CARTRIDGE) {
        td_reply_status(p, rq, TD_EXIT_CHANGE_CARTRIDGE_MODE_RESPONSE, 1);
        return;
    }
    c->workflow = TD_WORKFLOW_NONE;
    c->fill_button_down = false;
    c->ready_to_change = false;
    c->ready_at_ms = 0;
    td_reply_status(p, rq, TD_EXIT_CHANGE_CARTRIDGE_MODE_RESPONSE, 0);
    if (c->detecting || c->loaded) {
        return;
    }
    c->detecting = true;
    c->change_tx_id = rq->tx_id;
    c->detect_step = 1;
    c->detect_at_ms = td_now(p) + DETECT_STEP_MS;
    stream(p, TD_DETECTING_CARTRIDGE_STATE_STREAM_RESPONSE, rq->tx_id, 0);
}

/* A step of the check, in percent. At the last the cartridge is in: the
 * reservoir holds what was put in, or what it held if nothing was. */
static void detection_step(tandem_t *p)
{
    td_cartridge_t *c = &p->cartridge;
    int step = c->detect_step;
    if (step < DETECT_STEPS) {
        c->detect_step++;
        c->detect_at_ms = td_now(p) + DETECT_STEP_MS;
    } else {
        c->detect_at_ms = 0;
        if (c->detecting) {
            double units = c->inserted_units > 0 ? c->inserted_units : p->st.reservoir;
            c->detecting = false;
            c->loaded = true;
            c->inserted_units = 0;
            p->st.reservoir = units;
            td_history_cartridge_filled(p, units);
            td_changed(p);
            td_qualifying_event(p, TD_QE_REMAINING_INSULIN);
        }
    }
    stream(p, TD_DETECTING_CARTRIDGE_STATE_STREAM_RESPONSE, c->change_tx_id, (uint16_t)(step * 100 / DETECT_STEPS));
}

/* ---- filling the tubing --------------------------------------------------------------------- */

static void enter_fill_tubing_mode(tandem_t *p, const td_request_t *rq)
{
    td_cartridge_t *c = &p->cartridge;
    if (c->workflow != TD_WORKFLOW_NONE) {
        td_reply_status(p, rq, TD_ENTER_FILL_TUBING_MODE_RESPONSE, 1);
        return;
    }
    c->workflow = TD_WORKFLOW_FILL_TUBING;
    c->fill_tx_id = rq->tx_id;
    c->fill_button_down = false;
    c->fill_units = 0;
    td_reply_status(p, rq, TD_ENTER_FILL_TUBING_MODE_RESPONSE, 0);
}

/* The button down fills; let go, what went through while it was held leaves
 * the reservoir. */
static void fill_button(tandem_t *p, bool down)
{
    td_cartridge_t *c = &p->cartridge;
    int64_t now = td_now(p);
    if (down && !c->fill_button_down) {
        c->fill_held_since_ms = now;
    } else if (!down && c->fill_button_down) {
        double held = fmin(td_seconds(now - c->fill_held_since_ms), FILL_MAX_SECONDS);
        double units = fmin(fmax(held, 0) * FILL_TUBING_UNITS_PER_SECOND, p->st.reservoir);
        c->fill_units += units;
        p->st.reservoir -= units;
        td_changed(p);
    }
    c->fill_button_down = down;
}

bool tandem_fill_tubing_button(tandem_t *p, bool down)
{
    td_cartridge_t *c = &p->cartridge;
    if (!p->authenticated || c->workflow != TD_WORKFLOW_FILL_TUBING) {
        return false;
    }
    fill_button(p, down);
    c->fill_limit_at_ms = down ? td_now(p) + (int64_t)(FILL_MAX_SECONDS * 1000) : 0;
    stream(p, TD_FILL_TUBING_STATE_STREAM_RESPONSE, c->fill_tx_id, down);
    return true;
}

static void exit_fill_tubing_mode(tandem_t *p, const td_request_t *rq)
{
    td_cartridge_t *c = &p->cartridge;
    if (c->workflow != TD_WORKFLOW_FILL_TUBING) {
        td_reply_status(p, rq, TD_EXIT_FILL_TUBING_MODE_RESPONSE, 1);
        return;
    }
    fill_button(p, false);
    c->fill_limit_at_ms = 0;
    c->workflow = TD_WORKFLOW_NONE;
    bool filled = c->fill_units > 0;
    if (filled) {
        /* The new cartridge has its tubing: the change is done. */
        c->loaded = false;
        td_history_tubing_filled(p, c->fill_units);
        td_qualifying_event(p, TD_QE_REMAINING_INSULIN);
    }
    td_reply_status(p, rq, TD_EXIT_FILL_TUBING_MODE_RESPONSE, 0);
    stream(p, TD_EXIT_FILL_TUBING_MODE_STATE_STREAM_RESPONSE, rq->tx_id, filled ? 1 : 0);
}

/* ---- filling the cannula -------------------------------------------------------------------- */

/* Only with delivery suspended and no other procedure open. It goes in at a
 * bolus's speed. */
static void fill_cannula(tandem_t *p, const td_request_t *rq)
{
    td_cartridge_t *c = &p->cartridge;
    uint16_t milliunits = td_u16(rq->cargo);
    if (!milliunits || !p->st.suspended || c->workflow != TD_WORKFLOW_NONE || c->cannula_filling) {
        td_reply_status(p, rq, TD_FILL_CANNULA_RESPONSE, 1);
        return;
    }
    c->cannula_filling = true;
    c->cannula_units = (double)milliunits / 1000;
    c->cannula_tx_id = rq->tx_id;
    c->cannula_at_ms = td_now(p) + (int64_t)round(c->cannula_units / FILL_CANNULA_UNITS_PER_SECOND * 1000);
    td_reply_status(p, rq, TD_FILL_CANNULA_RESPONSE, 0);
    stream(p, TD_FILL_CANNULA_STATE_STREAM_RESPONSE, rq->tx_id, 0); /* filling */
}

static void cannula_filled(tandem_t *p)
{
    td_cartridge_t *c = &p->cartridge;
    c->cannula_at_ms = 0;
    if (!c->cannula_filling) {
        return;
    }
    c->cannula_filling = false;
    p->st.reservoir = fmax(p->st.reservoir - c->cannula_units, 0);
    td_history_cannula_filled(p, c->cannula_units);
    td_changed(p);
    td_qualifying_event(p, TD_QE_REMAINING_INSULIN);
    stream(p, TD_FILL_CANNULA_STATE_STREAM_RESPONSE, c->cannula_tx_id, 2); /* filled */
}

/* ---- the steps that take time ---------------------------------------------------------------- */

static bool due(int64_t at_ms, int64_t now)
{
    return at_ms && now >= at_ms;
}

void td_cartridge_tick(tandem_t *p)
{
    td_cartridge_t *c = &p->cartridge;
    int64_t now = td_now(p);
    if (due(c->ready_at_ms, now)) {
        tandem_cartridge_ready(p);
    }
    if (due(c->detect_at_ms, now)) {
        detection_step(p);
    }
    if (due(c->fill_limit_at_ms, now)) {
        /* Once: with no phone paired to be told, the button stays down. */
        c->fill_limit_at_ms = 0;
        tandem_fill_tubing_button(p, false);
    }
    if (due(c->cannula_at_ms, now)) {
        cannula_filled(p);
    }
}

const td_handler_t td_handlers_cartridge[] = {
    {TD_LOAD_STATUS_REQUEST, true, load_status},
    {TD_ENTER_CHANGE_CARTRIDGE_MODE_REQUEST, true, enter_change_cartridge_mode},
    {TD_EXIT_CHANGE_CARTRIDGE_MODE_REQUEST, true, exit_change_cartridge_mode},
    {TD_ENTER_FILL_TUBING_MODE_REQUEST, true, enter_fill_tubing_mode},
    {TD_EXIT_FILL_TUBING_MODE_REQUEST, true, exit_fill_tubing_mode},
    {TD_FILL_CANNULA_REQUEST, true, fill_cannula},
    {TD_MSG_COUNT, false, NULL},
};

/* HouseMech - A simple home web service to automate actions.
 *
 * Copyright 2025, Pascal Martin
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 *
 *
 * housemech_control.c - Interface with the control servers.
 *
 * SYNOPSYS:
 *
 * This module handles detection of, and communication with, the control
 * servers:
 * - Run periodic discoveries to find which server handles each control.
 * - Handle the HTTP control requests (and redirects).
 *
 * Each control is independent of each other: see the zone and feed
 * modules for the application logic that applies to controls.
 *
 * This module remembers which controls are active, so that it does not
 * have to stop every known control on cancel.
 *
 * int housemech_control_ready (void);
 *
 *    Return 1 is at least one control point is known, 0 otherwise.
 *    The purpose is to delay rules execution until at least one control
 *    service has been detected.
 *
 * void housemech_control_set (const char *name, const char *state,
 *                             int pulse, const char *reason, int verbose);
 *
 *    Set a control to the specified state for the duration of the pulse.
 *    The reason typically indicates what triggered this control. The verbose
 *    parameter controls the local generation of an event..
 *
 *    If the named control is not known on any server, the request is ignored.
 *
 * int housemech_control_start (const char *name, int pulse,
 *                              const char *reason, int verbose);
 *
 *    This function is equivalent to housemech_control_set() with state "on".
 *
 *    If the named control is not known on any server, the request is ignored.
 *
 * void housemech_control_cancel (const char *name, const char *reason);
 *
 *    Immediately stop a control, or all active controls if name is null.
 *    To stop a control means to set it to "off".
 *
 * const char *housemech_control_state (const char *name);
 *
 *    Return the current state of the specified control.
 *
 * void housemech_control_background (time_t now);
 *
 *    The periodic function that detects the control servers.
 *
 * int housemech_control_status (char *buffer, int size);
 *
 *    Return the status of control points in JSON format.
 */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include <echttp.h>
#include <echttp_libc.h>
#include <echttp_json.h>
#include <echttp_encoding.h>

#include "houselog.h"
#include "housediscover.h"

#include "housemech_rule.h"
#include "housemech_control.h"

#define DEBUG if (echttp_isdebug()) printf

static char **Providers = 0;
static int   ProvidersCount = 0;
static int   ProvidersAllocated = 0;

typedef struct {
    const char *name;
    char *state;
    char status;
    time_t deadline;
    char url[256];
} HouseControl;

static HouseControl *Controls = 0;
static int           ControlsCount = 0;
static int           ControlsSize = 0;

static int ControlsActive = 0;

static HouseControl *housemech_control_search (const char *name) {

    int i;
    for (i = 0; i < ControlsCount; ++i) {
        if (!strcmp (name, Controls[i].name)) return Controls + i;
    }

    // This control was never seen before.

    if (ControlsCount >= ControlsSize) {
        ControlsSize += 32;
        Controls = realloc (Controls, ControlsSize*sizeof(HouseControl));
        if (!Controls) {
            houselog_trace (HOUSE_FAILURE, name, "no more memory");
            exit (1);
        }
    }
    i = ControlsCount++;
    Controls[i].name = strdup(name);
    Controls[i].state = 0;
    Controls[i].status = 'u';
    Controls[i].deadline = 0;
    Controls[i].url[0] = 0; // Need to (re)learn.

    return Controls + i;
}

static ParserToken *housemech_control_prepare (int count) {

    static ParserToken *EventTokens = 0;
    static int EventTokensAllocated = 0;

    if (count > EventTokensAllocated) {
        int need = EventTokensAllocated = count + 128;
        EventTokens = realloc (EventTokens, need*sizeof(ParserToken));
    }
    return EventTokens;
}

static void housemech_control_update (const char *provider,
                                      char *data, int length) {

   int count = echttp_json_estimate(data);
   ParserToken *tokens = housemech_control_prepare (count);

   const char *error = echttp_json_parse (data, tokens, &count);
   if (error) {
       houselog_trace
           (HOUSE_FAILURE, provider, "JSON syntax error: %s", error);
       return;
   }
   if (count <= 0) {
       houselog_trace (HOUSE_FAILURE, provider, "no data");
       return;
   }

   int controls = echttp_json_search (tokens, ".control.status");
   if (controls <= 0) {
       houselog_trace (HOUSE_FAILURE, provider, "no control data");
       return;
   }

   int n = tokens[controls].length;
   if (n <= 0) return;

   int *innerlist = calloc (n, sizeof(int));
   error = echttp_json_enumerate (tokens+controls, innerlist, n);
   if (error) {
       houselog_trace (HOUSE_FAILURE, ".control.status",
                       "Cannot enumerate: %s", error);
       goto cleanup;
   }

   int  i;
   for (i = 0; i < n; ++i) {
       ParserToken *inner = tokens + controls + innerlist[i];
       HouseControl *control = housemech_control_search (inner->key);
       if (strcmp (control->url, provider)) {
           snprintf (control->url, sizeof(control->url), provider);
           control->status = 'i';
           houselog_event_local
               ("CONTROL", control->name, "ROUTE", "TO %s", control->url);
       }
       int stateidx = echttp_json_search (inner, ".state");
       if (stateidx > 0) {
           char *state = inner[stateidx].value.string;
           DEBUG ("Received point %s with state %s (previous: %s)\n", control->name, state, control->state?control->state:"unknown");
           if (control->state) {
               if (strcmp (state, control->state)) {
                   housemech_rule_trigger_control (control->name, state);
                   free (control->state);
                   control->state = strdup (state);
               }
           } else {
               control->state = strdup (state);
           }
       }
   }

cleanup:
   free (innerlist);
}

static void housemech_control_result
               (void *origin, int status, char *data, int length) {

   HouseControl *control = (HouseControl *)origin;

   status = echttp_redirected("GET");
   if (!status) {
       echttp_submit (0, 0, housemech_control_result, origin);
       return;
   }

   if (!ECHTTP_SUCCESS(status)) {
       if (control->status != 'e')
           houselog_trace (HOUSE_FAILURE, "control", "%s: HTTP %d %s",
                           control->name, status, echttp_reason());
       control->status  = 'e';
       control->deadline  = 0;
   }
   if (data && length) housemech_control_update (control->url, data, length);
}

static const char *housemech_printable_period (int h, const char *hlabel,
                                               int l, const char *llabel) {
    static char Printable[128];
    if (l > 0) {
        snprintf (Printable, sizeof(Printable),
                  "FOR %d %s%s, %d %s%s ", h, hlabel, (h>1)?"S":"",
                                      l, llabel, (l>1)?"S":"");
    } else {
        snprintf (Printable, sizeof(Printable),
                  "FOR %d %s%s ", h, hlabel, (h>1)?"S":"");
    }
    return Printable;
}

static const char *housemech_printable_duration (int duration) {

    if (duration <= 0) return "";
    if (duration > 86400) {
        duration += 1800; // Rounding.
        return housemech_printable_period (duration / 86400, "DAY",
                                           (duration % 86400) / 3600, "HOUR");
    } else if (duration > 3600) {
        duration += 30; // Rounding.
        return housemech_printable_period (duration / 3600, "HOUR",
                                           (duration % 3600) / 60, "MINUTE");
    } else if (duration > 60) {
        return housemech_printable_period (duration / 60, "MINUTE",
                                           duration % 60, "SECOND");
    }
    return housemech_printable_period (duration, "SECOND", 0, "");
}

static const char *housemech_printable_reason (const char *reason) {

    static char Printable[128];
    if (reason && (*reason > 0)) {
        snprintf (Printable, sizeof(Printable), " (%s)", reason);
    } else {
        Printable[0] = 0;
    }
    return Printable;
}

int housemech_control_ready (void) {
    return ControlsCount > 0;
}

static const char *housemech_control_cause (const char * reason) {
    static char Cause[256];
    if (reason) {
        snprintf (Cause, sizeof(Cause), "&cause=");
        int l = strlen(Cause);
        echttp_escape (reason, Cause+l, sizeof(Cause)-l);
    } else
        Cause[0] = 0;
    return Cause;
}

int housemech_control_set (const char *name, const char *state,
                           int pulse, const char *reason, int verbose) {

    time_t now = time(0);
    DEBUG ("%lld: Set %s to %s for %d seconds\n",
           (long long)now, name, state, pulse);

    HouseControl *control = housemech_control_search (name);
    if (! control->url[0]) {
        houselog_event ("CONTROL", name, "UNKNOWN", "");
        return 0;
    }

    // Force an event if there is a change of state, even when not verbose.
    char newstatus = 'a';
    if (strsame (state, "off")) newstatus = 'i';
    if ((control->status != newstatus) || verbose) {
        houselog_event ("CONTROL", name, state, "%sUSING %s%s",
                        housemech_printable_duration (pulse),
                        control->url,
                        housemech_printable_reason (reason));
    }

    char encoded[64];
    echttp_encoding_escape (name, encoded, sizeof(encoded));

    static char url[800];
    snprintf (url, sizeof(url),
              "%s/set?point=%s&state=%s&pulse=%d%s",
              control->url, encoded, state, pulse,
              housemech_control_cause(reason));
    const char *error = echttp_client ("GET", url);
    if (error) {
        houselog_trace (HOUSE_FAILURE, name,
                        "cannot issue request %s: %s", url, error);
        return 0;
    }
    DEBUG ("GET %s\n", url);
    echttp_submit (0, 0, housemech_control_result, (void *)control);
    if (pulse > 0)
        control->deadline = now + pulse;
    control->status = newstatus;
    if (newstatus == 'a') ControlsActive = 1;
    return 1;
}

int housemech_control_start (const char *name, int pulse,
                             const char *reason, int verbose) {
    return housemech_control_set (name, "on", pulse, reason, verbose);
}

static void housemech_control_stop (HouseControl *control, const char *reason) {

    if (control->status == 'a') control->status = 'i'; // No longer active here.

    if (! control->url[0]) return;

    char encoded[64];
    echttp_encoding_escape (control->name, encoded, sizeof(encoded));

    static char url[800];
    snprintf (url, sizeof(url),
              "%s/set?point=%s&state=off%s",
              control->url, encoded, housemech_control_cause(reason));
    const char *error = echttp_client ("GET", url);
    if (error) {
        houselog_trace (HOUSE_FAILURE, control->name,
                        "cannot issue request %s: %s", url, error);
        return;
    }
    DEBUG ("GET %s\n", url);
    echttp_submit (0, 0, housemech_control_result, (void *)control);
    control->deadline = 0;
}

void housemech_control_cancel (const char *name, const char *reason) {

    int i;
    time_t now = time(0);

    if (name) {
        DEBUG ("Trying to cancel point %s\n", name);
        HouseControl *control = housemech_control_search (name);
        if (control->url[0]) {
            DEBUG ("Canceling point %s\n", name);
            // Do not generate an event if the control was not activated by
            // this service instance: such spurious events are confusing.
            //
            if (control->status == 'a')
                houselog_event ("CONTROL", name, "CANCEL", "USING %s%s",
                                control->url,
                                housemech_printable_reason (reason));
            // Event if the control was not activated by this service instance,
            // still stop it, just to be sure.
            //
            housemech_control_stop (control, reason);
        }
        return;
    }
    DEBUG ("%lld: Cancel all zones and feeds\n", (long long)now);
    int stopped = 0;
    for (i = 0; i < ControlsCount; ++i) {
        // This is a broad cancel: as it would be too dangerous to turn off
        // every possible control point, limit the actions to pending (active)
        // actions initiated by this service instance only.
        //
        if (Controls[i].status == 'a') {
            if (!stopped) {
                stopped = 1;
                houselog_event ("CONTROL", "ALL", "CANCEL", "%s",
                                housemech_printable_reason (reason));
            }
            housemech_control_stop ( Controls + i, reason);
        }
    }
    ControlsActive = 0;
}

const char *housemech_control_state (const char *name) {
    HouseControl *control = housemech_control_search (name);
    if (! control->state) return "";
    return control->state;
}

static void housemech_control_discovered
               (void *origin, int status, char *data, int length) {

   const char *provider = (const char *) origin;

   status = echttp_redirected("GET");
   if (!status) {
       echttp_submit (0, 0, housemech_control_discovered, origin);
       return;
   }

   if (!ECHTTP_SUCCESS(status)) {
       houselog_trace (HOUSE_FAILURE, "scan",
                       "%s: HTTP %d %s", provider, status, echttp_reason());
       return;
   }

   if (data && length) housemech_control_update (provider, data, length);
}

static void housemech_control_scan_server
                (const char *service, void *context, const char *provider) {

    char url[256];

    if (ProvidersCount >= ProvidersAllocated) {
        ProvidersAllocated += 64;
        Providers = realloc (Providers, ProvidersAllocated*(sizeof(char *)));
    }
    Providers[ProvidersCount++] = strdup(provider); // Keep the string.

    snprintf (url, sizeof(url), "%s/status", provider);

    DEBUG ("Attempting discovery at %s\n", url);
    const char *error = echttp_client ("GET", url);
    if (error) {
        houselog_trace (HOUSE_FAILURE, provider,
                        "Cannot issue request %s: %s", url, error);
        return;
    }
    echttp_submit (0, 0, housemech_control_discovered, (void *)provider);
}

static void housemech_control_discover (time_t now) {

    static time_t latestdiscovery = 0;

    if (!now) { // This is a manual reset (force a discovery refresh)
        latestdiscovery = 0;
        return;
    }

    // If any new service was detected, force a scan now.
    //
    if ((latestdiscovery > 0) &&
        housediscover_changed ("control", latestdiscovery)) {
        latestdiscovery = 0;
    }

    // Even if nothing new was detected, still scan every few seconds, in case
    // the configuration of a service or the state of a control point changed.
    //
    if (now <= latestdiscovery + 2) return;
    latestdiscovery = now;

    // Rebuild the list of control servers, and then launch a discovery
    // refresh. This way we don't walk a stale cache while doing discovery.
    //
    DEBUG ("Reset providers cache\n");
    int i;
    for (i = 0; i < ProvidersCount; ++i) {
        if (Providers[i]) free(Providers[i]);
        Providers[i] = 0;
    }
    ProvidersCount = 0;
    DEBUG ("Proceeding with discovery\n");
    housediscovered ("control", 0, housemech_control_scan_server);
}

void housemech_control_background (time_t now) {

    if (ControlsActive) {
        ControlsActive = 0;
        int i;
        for (i = 0; i < ControlsCount; ++i) {
            if (Controls[i].deadline) {
                if (Controls[i].deadline < now) {
                    // No request: it automatically stops on end of pulse.
                    Controls[i].deadline = 0;
                    Controls[i].status  = 'i';
                } else {
                    ControlsActive = 1;
                }
            }
        }
    }
    housemech_control_discover (now);
}

int housemech_control_status (char *buffer, int size) {

    int i;
    int cursor = 0;
    const char *prefix = "";

    cursor = snprintf (buffer, size, ",\"servers\":[");
    if (cursor >= size) goto overflow;

    for (i = 0; i < ProvidersCount; ++i) {
        cursor += snprintf (buffer+cursor, size-cursor,
                            "%s\"%s\"", prefix, Providers[i]);
        if (cursor >= size) goto overflow;
        prefix = ",";
    }
    cursor += snprintf (buffer+cursor, size-cursor, "],\"controls\":[");
    if (cursor >= size) goto overflow;
    prefix = "";

    time_t now = time(0);

    for (i = 0; i < ControlsCount; ++i) {
        if (Controls[i].status != 'a') continue; // List only active controls.
        cursor += snprintf (buffer+cursor, size-cursor,
                            "%s[\"%s\",\"%s\",%d]",
                            prefix, Controls[i].name,
                            Controls[i].url,
                            (int)(Controls[i].deadline - now));
        if (cursor >= size) goto overflow;
        prefix = ",";
    }

    cursor += snprintf (buffer+cursor, size-cursor, "]");
    if (cursor >= size) goto overflow;

    return cursor;

overflow:
    houselog_trace (HOUSE_FAILURE, "STATUS",
                    "Buffer too small (need %d bytes)", cursor);
    buffer[0] = 0;
    return 0;
}

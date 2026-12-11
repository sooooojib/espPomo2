        // =========================================================================
        // 6. SUPABASE REALTIME SUBSCRIPTION
        // =========================================================================
        // Connection State Tracking
        // The ESP32 only sends updates on button presses and every 60s while a timer RUNS.
        // When paused it is silent on purpose (keeps WiFi traffic & heat low), so silence
        // while paused means IDLE (yellow), not OFFLINE. Only a running timer that goes
        // quiet past the timeout is treated as OFFLINE (red).
        let isSupabaseConnected = false;
        let isEspConnected = false;      // true when device is live (running) or idle (paused)
        let lastEspHeartbeat = 0;        // epoch ms of the last device update we know of
        const ESP_HEARTBEAT_TIMEOUT_MS = 90000; // running device syncs every 60s; allow 30s slack

        function deviceIsRunning() {
            return typeof isRunning !== 'undefined' && !!isRunning;
        }

        function formatLastSeen(epochMs) {
            if (!epochMs) return "NEVER";
            const secs = Math.max(0, Math.floor((Date.now() - epochMs) / 1000));
            if (secs < 60) return "JUST NOW";
            const mins = Math.floor(secs / 60);
            if (mins < 60) return `${mins} MIN AGO`;
            const hrs = Math.floor(mins / 60);
            if (hrs < 24) return `${hrs}H ${mins % 60}M AGO`;
            return `${Math.floor(hrs / 24)}D AGO`;
        }

        // Recompute isEspConnected from the last heartbeat and the device's run state
        function refreshEspPresence() {
            if (!lastEspHeartbeat) {
                isEspConnected = false;
            } else if (deviceIsRunning()) {
                isEspConnected = (Date.now() - lastEspHeartbeat) <= ESP_HEARTBEAT_TIMEOUT_MS;
            } else {
                isEspConnected = true; // paused/idle: silence is expected
            }
        }

        function evaluateConnectionStatus() {
            const connSub = document.getElementById("conn-sub");
            refreshEspPresence();

            if (isSupabaseConnected && isEspConnected && !deviceIsRunning()) {
                // Supabase online, device paused/idle -> YELLOW
                connDot.className = "w-2.5 h-2.5 rounded-full bg-yellow-400 border border-black";
                connLabel.innerText = "ESP32 IDLE";
                connLabel.className = "font-mono text-[10px] font-bold text-yellow-700 uppercase tracking-wider leading-none";
                if (connSub) {
                    connSub.innerText = `LAST SEEN ${formatLastSeen(lastEspHeartbeat)}`;
                    connSub.className = "text-[9px] font-mono text-yellow-700 font-bold leading-tight";
                }
                connPill.className = "flex items-center gap-2 bg-yellow-50 border-2 border-black px-3 py-1.5 rounded-lg shadow-none";
            } else if (isSupabaseConnected && isEspConnected) {
                // Both ESP32 hardware and Supabase cloud are connected -> GREEN
                connDot.className = "w-2.5 h-2.5 rounded-full bg-emerald-400 border border-black animate-ping";
                connLabel.innerText = "ESP32 BEAMED IN";
                connLabel.className = "font-mono text-[10px] font-bold text-emerald-700 uppercase tracking-wider leading-none";
                if (connSub) {
                    connSub.innerText = "PORT: 443 / SUPABASE ONLINE";
                    connSub.className = "text-[9px] font-mono text-emerald-600 font-bold leading-tight";
                }
                connPill.className = "flex items-center gap-2 bg-emerald-50 border-2 border-black px-3 py-1.5 rounded-lg shadow-none";
            } else {
                // Otherwise -> STAYS RED
                connDot.className = "w-2.5 h-2.5 rounded-full bg-red-500 border border-black animate-pulse";
                connPill.className = "flex items-center gap-2 bg-red-50 border-2 border-black px-3 py-1.5 rounded-lg shadow-none";

                if (!isSupabaseConnected) {
                    connLabel.innerText = "LINK DROPPED";
                    if (connSub) {
                        connSub.innerText = "SUPABASE OFFLINE";
                        connSub.className = "text-[9px] font-mono text-red-500 font-bold leading-tight";
                    }
                } else {
                    connLabel.innerText = "ESP32 OFFLINE";
                    if (connSub) {
                        connSub.innerText = lastEspHeartbeat
                            ? `LAST SEEN ${formatLastSeen(lastEspHeartbeat)}`
                            : "WAITING FOR HARDWARE";
                        connSub.className = "text-[9px] font-mono text-red-500 font-bold leading-tight";
                    }
                }
                connLabel.className = "font-mono text-[10px] font-bold text-red-700 uppercase tracking-wider leading-none";
            }
        }

        // Hardware Watchdog: every 5s re-evaluate (catches a running device going silent,
        // and keeps the "LAST SEEN X MIN AGO" text fresh)
        setInterval(() => {
            const wasConnected = isEspConnected;
            evaluateConnectionStatus();
            if (wasConnected && !isEspConnected) {
                console.warn(`ESP32 heartbeat timed out (> ${ESP_HEARTBEAT_TIMEOUT_MS / 1000}s without events while running)`);
            }
        }, 5000);

        // Bumped on every realtime device update, so a slower initial fetch that
        // started earlier can't overwrite newer state.
        let realtimeStateSeq = 0;

        async function fetchInitialState() {
            const seqAtStart = realtimeStateSeq;
            try {
                const { data, error } = await supabaseClient
                    .from('device_state')
                    .select('*')
                    .eq('id', 1)
                    .single();

                if (error) {
                    console.warn("Supabase fetch error:", error);
                    isSupabaseConnected = false;
                    isEspConnected = false;
                    evaluateConnectionStatus();
                    return;
                }

                isSupabaseConnected = true;

                if (data && seqAtStart === realtimeStateSeq) {
                    const updatedEpoch = data.updated_at ? new Date(data.updated_at).getTime() : NaN;
                    const state = { ...data };

                    // The device only syncs every 60 s while running: count down the
                    // time that passed since its last write so the page isn't behind.
                    if (state.is_running && !isNaN(updatedEpoch) && Number.isInteger(state.remaining_seconds)) {
                        const elapsed = Math.max(0, Math.floor((Date.now() - updatedEpoch) / 1000));
                        state.remaining_seconds = Math.max(0, state.remaining_seconds - elapsed);
                    }
                    applyState(state);

                    // Remember when the device last wrote its state; evaluateConnectionStatus()
                    // decides LIVE / IDLE / OFFLINE from this plus is_running.
                    if (!isNaN(updatedEpoch)) {
                        // Clamp to now in case the browser clock is behind the server
                        lastEspHeartbeat = Math.min(updatedEpoch, Date.now());
                    }
                }
                evaluateConnectionStatus();
            } catch (err) {
                console.error("Supabase fetch error:", err);
                isSupabaseConnected = false;
                isEspConnected = false;
                evaluateConnectionStatus();
            }
        }

        // One forced fetch (includes rows inserted after any in-flight request),
        // shared by the HUD stats and the stats page.
        async function refreshStatsWithLatestLogs() {
            const logs = await fetchAllSessionLogs(true);
            await Promise.all([
                typeof loadAnalytics === 'function' ? loadAnalytics(logs) : null,
                typeof loadTacticalStats === 'function' ? loadTacticalStats(logs) : null
            ]);
        }

        // Re-read device state + logs (after a reconnect, waking the laptop, etc.)
        let lastResyncAt = 0;
        async function resyncEverything(reason) {
            if (Date.now() - lastResyncAt < 5000) return; // collapse bursts
            lastResyncAt = Date.now();
            console.log("Resync:", reason);
            await fetchInitialState();
            await refreshStatsWithLatestLogs();
        }

        function handleChannelStatus(channelName, status) {
            if (status === 'SUBSCRIBED') {
                isSupabaseConnected = true;
                // A re-subscribe means we may have missed events while offline
                if (subscribedOnce[channelName]) resyncEverything(`${channelName} reconnected`);
                subscribedOnce[channelName] = true;
            } else if (status === 'CLOSED' || status === 'CHANNEL_ERROR' || status === 'TIMED_OUT') {
                isSupabaseConnected = false;
                isEspConnected = false;
            }
            evaluateConnectionStatus();
        }
        const subscribedOnce = {};

        // Sessions finished while the device was offline are uploaded later in a
        // burst: refresh the stats for those, but only celebrate fresh ones.
        const CELEBRATE_MAX_AGE_MS = 10 * 60 * 1000;

        function subscribeToRealtime() {
            if (!supabaseClient) return;
            // Live Hardware Device State Listener (id = 1)
            supabaseClient
                .channel('device_state_feed')
                .on(
                    'postgres_changes',
                    { event: 'UPDATE', schema: 'public', table: 'device_state', filter: 'id=eq.1' },
                    (payload) => {
                        console.log("ESP32 Hardware Event:", payload.new);
                        realtimeStateSeq++;
                        lastEspHeartbeat = Date.now();
                        isSupabaseConnected = true;
                        applyState(payload.new);
                        evaluateConnectionStatus();
                    }
                )
                .subscribe((status) => handleChannelStatus('device_state_feed', status));

            // Live Session Logs Auto-Refresh Listener (ESP32 Background HTTP POST Hook)
            supabaseClient
                .channel('shield_logs_channel')
                .on(
                    'postgres_changes',
                    { event: 'INSERT', schema: 'public', table: 'session_logs' },
                    async (payload) => {
                        console.log("ESP32 session logged:", payload.new);
                        lastEspHeartbeat = Date.now();
                        isSupabaseConnected = true;
                        evaluateConnectionStatus();

                        const logData = payload.new || {};
                        const doneAt = new Date(logData.completed_at).getTime();
                        const isFresh = isNaN(doneAt) || (Date.now() - doneAt) < CELEBRATE_MAX_AGE_MS;

                        if (isFresh) {
                            // The one celebration per finished session: fanfare sound,
                            // hero visuals (silent, so sounds don't stack), toast.
                            if (typeof AudioEngine !== 'undefined') AudioEngine.fanfare();
                            const activeHero = typeof currentHeroKey !== 'undefined' ? currentHeroKey : 'ironman';
                            if (typeof triggerSuperpower === 'function') triggerSuperpower(activeHero, { silent: true });

                            const durationMins = sessionMinutes(logData);
                            const xpGain = sessionXP(logData);
                            const label = phaseDisplayName(logData.phase);
                            showToast(`${label} COMPLETE: +${xpGain} XP (${durationMins} MINS)`, "done");
                        }

                        await refreshStatsWithLatestLogs();
                    }
                )
                .subscribe((status) => handleChannelStatus('shield_logs_channel', status));

            // Laptop wakes up / tab comes back / network returns: catch up
            document.addEventListener('visibilitychange', () => {
                if (document.visibilityState === 'visible') resyncEverything('tab visible');
            });
            window.addEventListener('online', () => resyncEverything('network online'));
        }

        function setConnectionStatus(status) {
            if (status === 'ONLINE') {
                isSupabaseConnected = true;
            } else if (status === 'ERROR' || status === 'OFFLINE') {
                isSupabaseConnected = false;
                isEspConnected = false;
            }
            evaluateConnectionStatus();
        }

        async function manualSync() {
            const spinner = document.getElementById('sync-spinner');
            if (spinner) spinner.classList.add('rotate-180');
            AudioEngine.repulsorZap();
            await fetchInitialState();
            await refreshStatsWithLatestLogs();
            setTimeout(() => {
                if (spinner) spinner.classList.remove('rotate-180');
                if (isSupabaseConnected && isEspConnected && !deviceIsRunning()) {
                    showToast(`ESP32 IDLE • LAST SEEN ${formatLastSeen(lastEspHeartbeat)}`, "sync");
                } else if (isSupabaseConnected && isEspConnected) {
                    showToast("ESP32 & SUPABASE SYNCED!", "sync");
                } else if (isSupabaseConnected) {
                    showToast("CLOUD ONLINE • ESP32 OFFLINE", "pause");
                } else {
                    showToast("CONNECTION FAILED: CHECK NETWORK", "pause");
                }
            }, 300);
        }


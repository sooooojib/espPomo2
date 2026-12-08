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

        async function fetchInitialState() {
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

                if (data) {
                    applyState(data);

                    // Remember when the device last wrote its state; evaluateConnectionStatus()
                    // decides LIVE / IDLE / OFFLINE from this plus is_running.
                    if (data.updated_at) {
                        const updatedEpoch = new Date(data.updated_at).getTime();
                        if (!isNaN(updatedEpoch)) {
                            // Clamp to now in case the browser clock is behind the server
                            lastEspHeartbeat = Math.min(updatedEpoch, Date.now());
                        }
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
                        lastEspHeartbeat = Date.now();
                        isSupabaseConnected = true;
                        applyState(payload.new);
                        evaluateConnectionStatus();
                    }
                )
                .subscribe((status) => {
                    if (status === 'SUBSCRIBED') {
                        isSupabaseConnected = true;
                    } else if (status === 'CLOSED' || status === 'CHANNEL_ERROR') {
                        isSupabaseConnected = false;
                        isEspConnected = false;
                    }
                    evaluateConnectionStatus();
                });

            // Live Session Logs Auto-Refresh Listener (ESP32 Background HTTP POST Hook)
            supabaseClient
                .channel('shield_logs_channel')
                .on(
                    'postgres_changes',
                    { event: 'INSERT', schema: 'public', table: 'session_logs' },
                    async (payload) => {
                        console.log("ESP32 Finished Work Session - Hardware Event:", payload.new);
                        lastEspHeartbeat = Date.now();
                        isSupabaseConnected = true;
                        evaluateConnectionStatus();

                        const logData = payload.new || {};

                        // Single celebration per finished session (sound + beam + toast)
                        if (typeof AudioEngine !== 'undefined') {
                            AudioEngine.fanfare();
                            setTimeout(() => {
                                if (AudioEngine.repulsorZap) AudioEngine.repulsorZap();
                            }, 350);
                        }
                        const activeHero = typeof currentHeroKey !== 'undefined' ? currentHeroKey : 'ironman';
                        if (typeof triggerHeroEnergyBeam === 'function') triggerHeroEnergyBeam(activeHero);
                        if (typeof triggerSuperpower === 'function') triggerSuperpower(activeHero);

                        const durationMins = sessionMinutes(logData);
                        const xpGain = sessionXP(logData);
                        const label = phaseDisplayName(logData.phase);
                        showToast(`${label} COMPLETE: +${xpGain} XP (${durationMins} MINS)`, "done");

                        // Run together so they share one paged fetch; loadAnalytics also
                        // refreshes the tactical debrief.
                        await Promise.all([
                            typeof loadAnalytics === 'function' ? loadAnalytics() : null,
                            typeof loadTacticalStats === 'function' ? loadTacticalStats() : null
                        ]);
                    }
                )
                .subscribe();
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
            await Promise.all([
                loadAnalytics(),
                typeof loadTacticalStats === 'function' ? loadTacticalStats() : null
            ]);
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


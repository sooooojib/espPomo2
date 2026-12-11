        // =========================================================================
        // 1. SUPABASE CLIENT & VIEW NAVIGATION
        // =========================================================================
        const SUPABASE_URL = "https://ykncypzibxorhaatyqah.supabase.co";
        const SUPABASE_KEY = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6InlrbmN5cHppYnhvcmhhYXR5cWFoIiwicm9sZSI6ImFub24iLCJpYXQiOjE3OTIxOTE4MDgsImV4cCI6MjEwNzc2NzgwOH0.cVWlzZOw5et55NiYcp3n1g6ophDvmp-GgCHyo9Vf5sI";

        let supabaseClient = null;
        try {
            if (typeof supabase !== 'undefined' && SUPABASE_URL && SUPABASE_KEY) {
                supabaseClient = supabase.createClient(SUPABASE_URL, SUPABASE_KEY);
            }
        } catch (err) {
            console.warn("Supabase client init:", err);
        }

        let currentActiveView = 'live-hud';

        const TARGET_TIMEZONE = 'Asia/Dhaka';

        function isCustomPhase(phase) {
            return phase === 'SPECIAL' || phase === 'CUSTOM';
        }

        // Convert UTC/ISO timestamp or Date object to 'YYYY-MM-DD' in Asia/Dhaka (UTC+6)
        function getDhakaDateKey(timestamp) {
            if (!timestamp) return null;
            const d = new Date(timestamp);
            if (isNaN(d.getTime())) return null;
            try {
                return d.toLocaleDateString('en-CA', { timeZone: TARGET_TIMEZONE });
            } catch (e) {
                // Fallback: manually apply +6h offset if browser lacks timeZone support
                const offsetMs = 6 * 60 * 60 * 1000;
                const dhakaDate = new Date(d.getTime() + offsetMs);
                return dhakaDate.toISOString().slice(0, 10);
            }
        }

        // Get 0-23 hour in Asia/Dhaka (UTC+6)
        function getDhakaHour(timestamp) {
            if (!timestamp) return 0;
            const d = new Date(timestamp);
            if (isNaN(d.getTime())) return 0;
            try {
                const str = d.toLocaleString('en-US', { timeZone: TARGET_TIMEZONE, hour: 'numeric', hourCycle: 'h23' });
                const h = parseInt(str, 10);
                return isNaN(h) ? 0 : (h % 24);
            } catch (e) {
                const offsetMs = 6 * 60 * 60 * 1000;
                const dhakaDate = new Date(d.getTime() + offsetMs);
                return dhakaDate.getUTCHours();
            }
        }

        // Get day of week (0=Sun, 1=Mon, 2=Tue, 3=Wed, 4=Thu, 5=Fri, 6=Sat) in Asia/Dhaka (UTC+6)
        function getDhakaDayOfWeek(timestamp) {
            if (!timestamp) return 0;
            const d = new Date(timestamp);
            if (isNaN(d.getTime())) return 0;
            try {
                const str = d.toLocaleString('en-US', { timeZone: TARGET_TIMEZONE, weekday: 'short' });
                const map = { 'Sun': 0, 'Mon': 1, 'Tue': 2, 'Wed': 3, 'Thu': 4, 'Fri': 5, 'Sat': 6 };
                return map[str] !== undefined ? map[str] : d.getDay();
            } catch (e) {
                const offsetMs = 6 * 60 * 60 * 1000;
                return new Date(d.getTime() + offsetMs).getUTCDay();
            }
        }

        // Check if an ISO timestamp belongs to "today" in Asia/Dhaka (UTC+6)
        function isDhakaToday(timestamp) {
            const key = getDhakaDateKey(timestamp);
            if (!key) return false;
            const todayKey = getDhakaDateKey(new Date());
            return key === todayKey;
        }

        // ---------------------------------------------------------------------
        // Shared helpers (storage, session math, escaping, paged log fetch)
        // ---------------------------------------------------------------------
        function safeStorageGet(key, fallback = null) {
            try {
                const v = window.localStorage.getItem(key);
                return v === null ? fallback : v;
            } catch (e) {
                return fallback;
            }
        }

        function safeStorageSet(key, value) {
            try { window.localStorage.setItem(key, value); } catch (e) { /* private mode / quota */ }
        }

        const DEFAULT_PHASE_MINUTES = { WORK: 25, SPECIAL: 25, CUSTOM: 25, SHORT_BREAK: 5, LONG_BREAK: 15 };

        function isFocusPhase(phase) {
            return phase === 'WORK' || isCustomPhase(phase);
        }

        function isBreakPhase(phase) {
            return phase === 'SHORT_BREAK' || phase === 'LONG_BREAK';
        }

        // Real length of a logged session in minutes (falls back to the phase default)
        function sessionMinutes(log) {
            if (!log) return 0;
            const n = Number(log.duration_minutes);
            if (Number.isFinite(n) && n > 0) return n;
            return DEFAULT_PHASE_MINUTES[log.phase] || 25;
        }

        // XP: focus +10/min, break +5/min
        function sessionXP(log) {
            if (!log) return 0;
            const mins = sessionMinutes(log);
            if (isFocusPhase(log.phase)) return mins * 10;
            if (isBreakPhase(log.phase)) return mins * 5;
            return 0;
        }

        function phaseDisplayName(phase) {
            if (phase === 'WORK') return 'WORK';
            if (isCustomPhase(phase)) return 'SPECIAL';
            if (isBreakPhase(phase)) return 'BREAK';
            return String(phase || 'UNKNOWN');
        }

        function escapeHtml(value) {
            return String(value == null ? '' : value)
                .replace(/&/g, '&amp;')
                .replace(/</g, '&lt;')
                .replace(/>/g, '&gt;')
                .replace(/"/g, '&quot;')
                .replace(/'/g, '&#39;');
        }

        // Fetch every session_logs row (Supabase caps a single request at 1000 rows).
        // Concurrent callers share one in-flight request. Pass force=true when a
        // new row may have been inserted after an in-flight request started
        // (e.g. from the realtime INSERT handler): one more fetch is queued.
        // On error the last good result is returned so a network blip never
        // wipes the dashboard.
        const SESSION_LOG_PAGE = 1000;
        let _sessionLogsCache = null;
        let _sessionLogsInFlight = null;
        let _sessionLogsQueued = null;

        async function _fetchSessionLogsOnce() {
            try {
                const all = [];
                const seen = new Set();
                for (let from = 0; ; from += SESSION_LOG_PAGE) {
                    const { data, error } = await supabaseClient
                        .from('session_logs')
                        .select('*')
                        .order('completed_at', { ascending: false })
                        .order('id', { ascending: false }) // stable order across pages
                        .range(from, from + SESSION_LOG_PAGE - 1);
                    if (error) throw error;
                    if (!data || data.length === 0) break;
                    for (const row of data) {
                        // An insert between page requests shifts offsets: skip repeats
                        const key = row.id != null ? row.id : `${row.completed_at}|${row.phase}`;
                        if (seen.has(key)) continue;
                        seen.add(key);
                        all.push(row);
                    }
                    if (data.length < SESSION_LOG_PAGE) break;
                }
                _sessionLogsCache = all;
                return all;
            } catch (err) {
                console.warn('fetchAllSessionLogs:', err);
                return _sessionLogsCache || [];
            }
        }

        function fetchAllSessionLogs(force = false) {
            if (!supabaseClient) return Promise.resolve(_sessionLogsCache || []);
            if (_sessionLogsInFlight) {
                if (!force) return _sessionLogsInFlight;
                // Run once more after the current request so new rows are included
                if (!_sessionLogsQueued) {
                    _sessionLogsQueued = _sessionLogsInFlight.then(() => {
                        _sessionLogsQueued = null;
                        return fetchAllSessionLogs();
                    });
                }
                return _sessionLogsQueued;
            }
            _sessionLogsInFlight = _fetchSessionLogsOnce().finally(() => {
                _sessionLogsInFlight = null;
            });
            return _sessionLogsInFlight;
        }

        // Last N Dhaka calendar date keys, oldest first (today included)
        function lastDhakaDateKeys(n) {
            const keys = [];
            const now = Date.now();
            for (let i = n - 1; i >= 0; i--) {
                keys.push(getDhakaDateKey(new Date(now - i * 86400000)));
            }
            return keys;
        }

        function switchView(viewName) {
            currentActiveView = viewName;
            if (typeof AudioEngine !== 'undefined') {
                if (AudioEngine.uiTick) AudioEngine.uiTick();
            }

            const liveHudView = document.getElementById('live-hud-view');
            const statsView = document.getElementById('stats-view');
            const tabLive = document.getElementById('tab-live-hud');
            const tabStats = document.getElementById('tab-stats');

            if (viewName === 'live-hud') {
                if (liveHudView) liveHudView.classList.remove('hidden');
                if (statsView) statsView.classList.add('hidden');

                if (tabLive) {
                    tabLive.className = "neo-btn px-5 py-2.5 font-comic tracking-wide text-lg border-2 border-black bg-[#FACC15] text-black shadow-neo flex items-center gap-2 cursor-pointer transition-all";
                }
                if (tabStats) {
                    tabStats.className = "neo-btn px-5 py-2.5 font-comic tracking-wide text-lg border-2 border-black bg-white text-zinc-600 hover:bg-zinc-100 shadow-neo flex items-center gap-2 cursor-pointer transition-all";
                }
            } else {
                if (liveHudView) liveHudView.classList.add('hidden');
                if (statsView) statsView.classList.remove('hidden');

                if (tabLive) {
                    tabLive.className = "neo-btn px-5 py-2.5 font-comic tracking-wide text-lg border-2 border-black bg-white text-zinc-600 hover:bg-zinc-100 shadow-neo flex items-center gap-2 cursor-pointer transition-all";
                }
                if (tabStats) {
                    tabStats.className = "neo-btn px-5 py-2.5 font-comic tracking-wide text-lg border-2 border-black bg-[#FACC15] text-black shadow-neo flex items-center gap-2 cursor-pointer transition-all";
                }

                loadTacticalStats();
            }

            if (window.lucide) lucide.createIcons();
        }


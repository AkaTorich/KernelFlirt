using System.IO;
using System.Reflection;
using System.Runtime.Loader;
using KernelFlirt.SDK;

namespace KernelFlirt.UI.Services;

public class PluginLoadContext : AssemblyLoadContext
{
    private readonly AssemblyDependencyResolver _resolver;

    public PluginLoadContext(string pluginPath) : base(isCollectible: true)
    {
        _resolver = new AssemblyDependencyResolver(pluginPath);
    }

    protected override Assembly? Load(AssemblyName assemblyName)
    {
        // Share SDK assembly from default context
        if (assemblyName.Name == "KernelFlirt.SDK")
            return null;

        string? assemblyPath = _resolver.ResolveAssemblyToPath(assemblyName);
        return assemblyPath != null ? LoadFromAssemblyPath(assemblyPath) : null;
    }
}

public class LoadedPlugin
{
    public required IKernelFlirtPlugin Plugin { get; init; }
    public required PluginLoadContext Context { get; init; }
    public required string DllPath { get; init; }
    public DebuggerApiAdapter? Adapter { get; init; }
    public bool Enabled { get; set; } = true;
}

public class PluginManager
{
    private readonly List<LoadedPlugin> _plugins = [];
    private readonly Action<string> _log;

    public IReadOnlyList<LoadedPlugin> Plugins => _plugins;

    /// <summary>Called before each plugin.Initialize() so UI can track which plugin owns which tabs/menus.</summary>
    public Action<string>? OnPluginInitializing { get; set; }

    public PluginManager(Action<string> log)
    {
        _log = log;
    }

    /// <summary>
    /// Load plugins from directory. apiFactory creates a per-plugin adapter so each can be enabled/disabled independently.
    /// </summary>
    public void LoadPlugins(string pluginsDir, Func<DebuggerApiAdapter> apiFactory)
    {
        if (!Directory.Exists(pluginsDir))
        {
            Directory.CreateDirectory(pluginsDir);
            _log($"[Plugins] Created plugins directory: {pluginsDir}");
            return;
        }

        var dllFiles = Directory.GetFiles(pluginsDir, "*.dll", SearchOption.AllDirectories);
        foreach (string dllPath in dllFiles)
        {
            // Skip KernelFlirt.SDK.dll if it ended up in plugins folder
            if (Path.GetFileName(dllPath).Equals("KernelFlirt.SDK.dll", StringComparison.OrdinalIgnoreCase))
                continue;

            try
            {
                var context = new PluginLoadContext(dllPath);
                var assembly = context.LoadFromAssemblyPath(Path.GetFullPath(dllPath));
                var pluginTypes = assembly.GetTypes()
                    .Where(t => typeof(IKernelFlirtPlugin).IsAssignableFrom(t) && !t.IsInterface && !t.IsAbstract);

                foreach (var type in pluginTypes)
                {
                    DebuggerApiAdapter? adapter = null;
                    try
                    {
                        adapter = apiFactory();
                        var plugin = (IKernelFlirtPlugin)Activator.CreateInstance(type)!;
                        OnPluginInitializing?.Invoke(plugin.Name);
                        plugin.Initialize(adapter);
                        _plugins.Add(new LoadedPlugin
                        {
                            Plugin = plugin,
                            Context = context,
                            DllPath = dllPath,
                            Adapter = adapter
                        });
                        _log($"[Plugins] Loaded: {plugin.Name} v{plugin.Version} ({Path.GetFileName(dllPath)})");
                    }
                    catch (Exception ex)
                    {
                        // Адаптер уже подписан на события менеджера, а плагин мог успеть
                        // подписаться на события адаптера до исключения — без отключения
                        // «незагруженный» плагин продолжал бы получать события и фильтры.
                        if (adapter != null) adapter.Enabled = false;
                        _log($"[Plugins] Failed to initialize {type.Name}: {ex.Message}");
                    }
                }
            }
            catch (Exception ex)
            {
                _log($"[Plugins] Failed to load {Path.GetFileName(dllPath)}: {ex.Message}");
            }
        }

        _log($"[Plugins] {_plugins.Count} plugin(s) loaded");
    }

    /// <summary>Called by MainWindow to let us hide/show plugin tabs.</summary>
    public Action<string, bool>? SetTabVisible { get; set; }

    public void SetPluginEnabled(LoadedPlugin plugin, bool enabled)
    {
        plugin.Enabled = enabled;
        if (plugin.Adapter != null)
            plugin.Adapter.Enabled = enabled;

        // Hide/show tab in UI
        SetTabVisible?.Invoke(plugin.Plugin.Name, enabled);

        // Persist via SaveSettings callback (writes to kf_settings.txt)
        OnSettingsChanged?.Invoke();

        _log($"[Plugins] {plugin.Plugin.Name}: {(enabled ? "enabled" : "disabled")}");
    }

    /// <summary>Apply saved disabled state after all plugins are loaded.</summary>
    public void ApplyPersistedState(string disabledCsv)
    {
        if (string.IsNullOrWhiteSpace(disabledCsv)) return;
        var disabled = new HashSet<string>(
            disabledCsv.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries));
        foreach (var p in _plugins)
        {
            if (disabled.Contains(p.Plugin.Name))
                SetPluginEnabled(p, false);
        }
    }

    /// <summary>Raised when plugin enabled state changes — host should call SaveSettings.</summary>
    public Action? OnSettingsChanged { get; set; }

    public void UnloadAll()
    {
        foreach (var loaded in _plugins)
        {
            try
            {
                loaded.Plugin.Shutdown();
            }
            catch (Exception ex)
            {
                _log($"[Plugins] Error shutting down {loaded.Plugin.Name}: {ex.Message}");
            }
        }
        _plugins.Clear();
    }

    // Event forwarding - call these from MainViewModel
    public event Action<PluginDebugEvent>? OnDebugEvent;
    public event Action? OnConnected;
    public event Action? OnDisconnected;
    public event Action? OnBreakStateEntered;
    public event Action? OnBreakStateExited;
    public event Action? OnBeforeRun;
    public event Func<PluginDebugEvent, bool>? OnDebugEventFilter;

    // Action callbacks - set by MainViewModel for plugin→VM calls
    public Action? ContinueAction { get; set; }
    public Action? SingleStepAction { get; set; }
    public Action? StepOverAction { get; set; }
    public Action? StepOutAction { get; set; }
    public Action<ulong>? RunToCursorAction { get; set; }
    public Action? SkipInstructionAction { get; set; }
    public Action? PauseAction { get; set; }

    public void NotifyDebugEvent(PluginDebugEvent evt) => SafeInvokeEach(OnDebugEvent, h => h(evt));
    public void NotifyConnected() => SafeInvokeEach(OnConnected, h => h());
    public void NotifyDisconnected() => SafeInvokeEach(OnDisconnected, h => h());
    public void NotifyBreakStateEntered() => SafeInvokeEach(OnBreakStateEntered, h => h());
    public void NotifyBreakStateExited() => SafeInvokeEach(OnBreakStateExited, h => h());
    public void NotifyBeforeRun() => SafeInvokeEach(OnBeforeRun, h => h());

    /// <summary>
    /// Run debug event filters. Returns true if any plugin handled the event
    /// (UI should NOT break).
    /// </summary>
    public bool RunDebugEventFilters(PluginDebugEvent evt)
    {
        var filter = OnDebugEventFilter;
        if (filter == null) return false;

        foreach (var handler in filter.GetInvocationList().Cast<Func<PluginDebugEvent, bool>>())
        {
            try
            {
                if (handler(evt))
                    return true;
            }
            catch (Exception ex)
            {
                _log($"[Plugins] Event filter error: {ex.Message}");
            }
        }
        return false;
    }

    /// <summary>
    /// Вызывает каждый подписчик отдельно: при вызове всей цепочки разом
    /// исключение одного плагина обрывало доставку события остальным.
    /// </summary>
    private void SafeInvokeEach<T>(T? multicast, Action<T> invoke) where T : Delegate
    {
        if (multicast == null) return;
        foreach (var d in multicast.GetInvocationList())
        {
            try { invoke((T)d); }
            catch (Exception ex) { _log($"[Plugins] Event handler error: {ex.Message}"); }
        }
    }
}

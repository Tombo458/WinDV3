using System.Collections.ObjectModel;
using System.ComponentModel;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml.Controls;
using WinDV.Interop;
using WinDV.Services;

namespace WinDV.ViewModels;

public enum Tool
{
    Capture = 0,
    Record = 1,
}

/// <summary>
/// The main window's state and commands. Capture: the transport buttons drive the
/// camcorder and the preview follows the tape; REC writes AVI files. Record to
/// tape: Play records the chosen files onto the tape, Pause holds the current
/// frame, Stop resets.
/// </summary>
public sealed partial class MainViewModel : ObservableObject
{
    private static readonly TimeSpan PollInterval = TimeSpan.FromMilliseconds(200);
    // A camcorder arrives as several device interfaces, and the driver needs a
    // moment before the graph can be built.
    private static readonly TimeSpan DeviceSettleTime = TimeSpan.FromSeconds(1.5);

    private readonly SettingsStore _settings;
    private readonly DispatcherQueue _dispatcher;
    private readonly DispatcherQueueTimer _timer;
    private readonly DispatcherQueueTimer _deviceTimer;
    private readonly SemaphoreSlim _busy = new(1, 1);
    private readonly HashSet<string> _presentDevices = [];
    private DeviceChangeWatcher? _deviceWatcher;
    private bool _waitingForDevice;
    private DvEngine? _engine;
    private EngineStatus _status;
    private bool _exitOnFinish;
    private string _capturingTo = "";
    private string _fileProblem = ""; // of this capture, or the last one until REC is pressed again
    private bool _tapeHeld;           // paused or wound from here
    private bool _suppressToolChange;

    public MainViewModel(SettingsStore settings, DispatcherQueue dispatcher)
    {
        _settings = settings;
        // No engine is attached yet, so these don't trigger pipeline rebuilds.
        SelectedTool = (Tool)settings.SelectedTool;
        CaptureDevice = settings.CaptureDevice;
        RecordDevice = settings.RecordDevice;
        CaptureFolder = settings.CaptureFolder;
        RecordFiles = settings.RecordFile;
        PreviewVolume = settings.PreviewVolume;
        PreviewMuted = settings.PreviewMuted;
        Timecode = FormatTimecode(-1);
        RecordedAt = StatusText = DeckText = DroppedText = ErrorMessage = SignalText = DiskText = FileFrameText = "";
        ErrorTitle = "Something went wrong";
        ErrorSeverity = InfoBarSeverity.Error;
        UpdateTitle = "";
        UpdateUri = new Uri(Views.AboutDialog.ProjectUrl);
        UpdateCheckStatus = "";
        IsInstalledCopy = InstallInfo.IsInstalledCopy();

        _dispatcher = dispatcher;
        _timer = dispatcher.CreateTimer();
        _timer.Interval = PollInterval;
        _timer.Tick += (_, _) => UpdateStatus();
        _deviceTimer = dispatcher.CreateTimer();
        _deviceTimer.Interval = DeviceSettleTime;
        _deviceTimer.IsRepeating = false;
        _deviceTimer.Tick += (_, _) => _ = OnDevicesChangedAsync();
    }

    /// <summary>The window should close (a command-line run has finished).</summary>
    public event EventHandler? CloseRequested;

    public SettingsStore Settings => _settings;

    public ObservableCollection<string> Devices { get; } = [];

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(IsCaptureTool), nameof(IsRecordTool))]
    [NotifyCanExecuteChangedFor(nameof(PlayCommand), nameof(PauseCommand), nameof(StopCommand),
        nameof(FastForwardCommand), nameof(RewindCommand), nameof(RecCommand),
        nameof(CaptureTapeCommand))]
    public partial Tool SelectedTool { get; set; }

    [ObservableProperty] public partial string CaptureDevice { get; set; }
    [ObservableProperty] public partial string RecordDevice { get; set; }
    [ObservableProperty] public partial string CaptureFolder { get; set; }
    [ObservableProperty] public partial string RecordFiles { get; set; }

    [ObservableProperty] public partial string Timecode { get; set; }
    [ObservableProperty] public partial string RecordedAt { get; set; }
    [ObservableProperty] public partial string StatusText { get; set; }
    [ObservableProperty] public partial string DeckText { get; set; }
    [ObservableProperty] public partial string DroppedText { get; set; }
    [ObservableProperty] public partial double QueueFill { get; set; }
    [ObservableProperty] public partial bool IsQueueVisible { get; set; }
    [ObservableProperty] public partial double FileFrameFill { get; set; }
    [ObservableProperty] public partial string FileFrameText { get; set; }

    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(CaptureTapeCommand), nameof(StopCommand))]
    public partial bool IsCapturing { get; set; }

    /// <summary>WinDV is running the tape itself: rewinding, or repairing missing parts.</summary>
    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(PlayCommand), nameof(PauseCommand), nameof(FastForwardCommand),
        nameof(RewindCommand), nameof(CaptureTapeCommand))]
    public partial bool IsRunningTape { get; set; }

    /// <summary>The last capture has missing parts and the camcorder can be sent back for them.</summary>
    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(RepairCommand))]
    public partial bool CanRepair { get; set; }

    [ObservableProperty] public partial bool IsRecordingToTape { get; set; }
    [ObservableProperty] public partial bool IsPlaying { get; set; }
    [ObservableProperty] public partial bool IsPaused { get; set; }
    /// <summary>Winding or cueing forward: lights up Fast-forward.</summary>
    [ObservableProperty] public partial bool IsGoingForward { get; set; }
    /// <summary>Winding or cueing backward: lights up Rewind.</summary>
    [ObservableProperty] public partial bool IsGoingBackward { get; set; }

    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(PlayCommand), nameof(PauseCommand), nameof(StopCommand),
        nameof(FastForwardCommand), nameof(RewindCommand), nameof(RecCommand), nameof(RepairCommand),
        nameof(CaptureTapeCommand))]
    public partial bool IsBusy { get; set; }

    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(PlayCommand), nameof(PauseCommand), nameof(StopCommand),
        nameof(FastForwardCommand), nameof(RewindCommand), nameof(RecCommand),
        nameof(CaptureTapeCommand))]
    public partial bool CanControlDeck { get; set; }

    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(RecCommand), nameof(CaptureTapeCommand))]
    public partial bool IsLive { get; set; }

    /// <summary>A pipeline is running, so the preview window has something to show.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(ShowsPlaceholder))]
    public partial bool HasPicture { get; set; }

    public bool ShowsPlaceholder => !HasPicture;

    /// <summary>The live preview's audio volume, 0-100. Applied to the engine immediately.</summary>
    [ObservableProperty] public partial int PreviewVolume { get; set; }
    [ObservableProperty] public partial bool PreviewMuted { get; set; }

    partial void OnPreviewVolumeChanged(int value) => ApplyOptions();
    partial void OnPreviewMutedChanged(bool value) => ApplyOptions();

    [RelayCommand]
    private void ToggleMute() => PreviewMuted = !PreviewMuted;

    /// <summary>"Signal" / "No signal": whether DV frames are arriving from the source.</summary>
    [ObservableProperty] public partial string SignalText { get; set; }
    [ObservableProperty] public partial bool HasSignal { get; set; }

    /// <summary>Free space where captures go, e.g. "412 GB free, about 31 h of DV".</summary>
    [ObservableProperty] public partial string DiskText { get; set; }
    [ObservableProperty] public partial bool IsDiskLow { get; set; }

    [ObservableProperty] public partial string ErrorTitle { get; set; }
    [ObservableProperty] public partial InfoBarSeverity ErrorSeverity { get; set; }
    [ObservableProperty] public partial string ErrorMessage { get; set; }
    [ObservableProperty] public partial bool HasError { get; set; }

    /// <summary>A newer WinDV is out: "WinDV 2.2.3 is available".</summary>
    [ObservableProperty] public partial string UpdateTitle { get; set; }
    [ObservableProperty] public partial Uri UpdateUri { get; set; }
    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(InstallUpdateCommand))]
    public partial bool HasUpdate { get; set; }

    /// <summary>Result text for the Settings page's "Check Now" button.</summary>
    [ObservableProperty] public partial string UpdateCheckStatus { get; set; }

    /// <summary>Whether "Update Now" can offer to download and run the installer itself
    /// (the portable zip has nothing to run it on top of).</summary>
    public bool IsInstalledCopy { get; }

    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(InstallUpdateCommand))]
    public partial bool IsUpdating { get; set; }
    [ObservableProperty] public partial string UpdateInstallError { get; set; } = "";

    public bool IsCaptureTool => SelectedTool == Tool.Capture;
    public bool IsRecordTool => SelectedTool == Tool.Record;

    public void Attach(DvEngine engine)
    {
        _engine = engine;
        _engine.Error += (_, message) => _ = OnEngineErrorAsync(message);
        _engine.FileProblem += (_, message) => ReportFileProblem(message);
        _engine.DvTimeChanged += (_, _) => UpdateStatus();
        _deviceWatcher = new DeviceChangeWatcher(_dispatcher);
        _deviceWatcher.Changed += (_, _) => RestartDeviceTimer();
        _timer.Start();
    }

    public void Detach()
    {
        _timer.Stop();
        _deviceTimer.Stop();
        _deviceWatcher?.Dispose();
        _deviceWatcher = null;
        StoreChoices();
        _engine = null;
    }

    // What is chosen in the main window, for the settings.
    private void StoreChoices()
    {
        _settings.SelectedTool = (int)SelectedTool;
        _settings.CaptureDevice = CaptureDevice;
        _settings.RecordDevice = RecordDevice;
        _settings.CaptureFolder = CaptureFolder;
        _settings.RecordFile = RecordFiles;
        _settings.PreviewVolume = PreviewVolume;
        _settings.PreviewMuted = PreviewMuted;
    }

    /// <summary>First start: devices, then the pipeline or the command-line job.</summary>
    public async Task StartAsync(ParsedCommandLine? commandLine)
    {
        await RefreshDevicesAsync();
        if (commandLine is null || commandLine.Mode == CommandLineMode.Interactive)
        {
            await RunAsync(InitPipelineAsync, resetOnError: false);
            return;
        }

        _exitOnFinish = commandLine.ExitOnFinish;
        _suppressToolChange = true;
        if (commandLine.Mode == CommandLineMode.Capture)
        {
            SelectedTool = Tool.Capture;
            string files = commandLine.Files.Trim();
            string? fileBase = files.Length > 0 ? Path.GetFullPath(files) : null;
            CaptureFolder = Path.GetDirectoryName(fileBase) ?? "";
            _suppressToolChange = false;
            await RunAsync(async () =>
            {
                await BuildCaptureAsync();
                await StartCaptureAsync(commandLine.Duration, fileBase: fileBase);
            });
        }
        else
        {
            SelectedTool = Tool.Record;
            RecordFiles = commandLine.Files;
            _suppressToolChange = false;
            await RunAsync(async () =>
            {
                await BuildRecordAsync();
                await Engine.RecordStartAsync();
            });
        }
    }

    /// <summary>Called when the window closes: leaves the deck stopped if WinDV was driving it.</summary>
    public async Task ShutdownAsync()
    {
        if (_engine is null)
        {
            return;
        }

        try
        {
            if (IsCaptureTool && CanControlDeck && _settings.DeckControl)
            {
                await _engine.TransportAsync(DeckCommand.Stop);
            }
        }
        catch (EngineException)
        {
            // Closing anyway.
        }
    }

    /// <summary>The refresh button: also connects, e.g. once another program has let go of the camcorder.</summary>
    [RelayCommand]
    private async Task LookForDevicesAsync()
    {
        await RefreshDevicesAsync();
        if (!IsBusy && IsCaptureTool && _engine?.GetStatus().State == EngineState.Idle)
        {
            await RunAsync(InitPipelineAsync, resetOnError: false);
        }
    }

    private async Task RefreshDevicesAsync()
    {
        if (_engine is null)
        {
            return;
        }

        string[] devices;
        try
        {
            devices = await _engine.ListDevicesAsync();
        }
        catch (EngineException e)
        {
            ShowError(e.Message);
            return;
        }

        string capture = CaptureDevice, record = RecordDevice;
        _presentDevices.Clear();
        _presentDevices.UnionWith(devices);
        Devices.Clear();
        foreach (string device in devices)
        {
            Devices.Add(device);
        }

        // Keep the saved choices selectable even while the device is unplugged.
        foreach (string saved in new[] { capture, record })
        {
            if (saved.Length > 0 && !Devices.Contains(saved))
            {
                Devices.Add(saved);
            }
        }
        CaptureDevice = capture;
        RecordDevice = record;
        // The values may be unchanged, but the lists they select from are new.
        OnPropertyChanged(nameof(CaptureDevice));
        OnPropertyChanged(nameof(RecordDevice));
    }

    public void DismissError()
    {
        HasError = false;
        ErrorMessage = "";
    }

    /// <summary>Settings changed: push the engine options, and rebuild if the pipeline depends on them.</summary>
    public void ApplySettings()
    {
        ApplyOptions();
        StoreChoices();
        _settings.TrySave(); // now, not only when WinDV is closed normally
        if (!_settings.CheckForUpdates)
        {
            HasUpdate = false;
        }
        else if (!HasUpdate)
        {
            _ = CheckForUpdatesAsync();
        }
    }

    // ------------------------------------------------------------------ Updates

    private const long UpdateCheckIntervalSeconds = 24 * 60 * 60;

    /// <summary>
    /// Shows a notice when GitHub has a newer release. The last answer is kept, so
    /// a known update shows straight away; GitHub itself is asked at most once a day,
    /// unless <paramref name="force"/> skips both that throttle and the enabled setting
    /// (the Settings page's "Check Now" button), in which case <see cref="UpdateCheckStatus"/>
    /// is also filled in with the outcome.
    /// </summary>
    public async Task CheckForUpdatesAsync(bool force = false)
    {
        if (!force && !_settings.CheckForUpdates)
        {
            return;
        }

        ShowKnownUpdate();

        long now = DateTimeOffset.UtcNow.ToUnixTimeSeconds();
        if (!force && now - _settings.LastUpdateCheck is >= 0 and < UpdateCheckIntervalSeconds)
        {
            return;
        }

        UpdateCheckResult result = await UpdateChecker.GetLatestReleaseAsync();
        if (result.Outcome == UpdateCheckOutcome.CheckFailed)
        {
            if (force)
            {
                UpdateCheckStatus = "Couldn't reach GitHub. Try again later.";
            }

            return; // no answer: ask again next time
        }

        _settings.LastUpdateCheck = now;
        _settings.LatestRelease = result.Tag ?? "";
        if (force)
        {
            UpdateCheckStatus = result.Outcome == UpdateCheckOutcome.Available
                ? $"WinDV {UpdateChecker.NewerThanCurrent(result.Tag)?.ToString(3)} is available."
                : "You're up to date.";
        }

        ShowKnownUpdate();
    }

    /// <summary>The notice was closed: don't mention this release again.</summary>
    public void DismissUpdate()
    {
        HasUpdate = false;
        _settings.DismissedRelease = _settings.LatestRelease;
    }

    [RelayCommand(CanExecute = nameof(CanInstallUpdate))]
    private async Task InstallUpdateAsync()
    {
        UpdateInstallError = "";
        if (IsTapeInUse)
        {
            UpdateInstallError = UpdateWaitsText;
            return;
        }

        IsUpdating = true;
        string? installerPath = null;
        try
        {
            UpdateCheckResult result = await UpdateChecker.GetLatestReleaseAsync();
            UpdateAsset? asset = result.Tag is not null
                ? UpdateChecker.FindInstallerAsset(result.Assets, result.Tag)
                : null;
            if (result.Outcome != UpdateCheckOutcome.Available || asset is null)
            {
                UpdateInstallError = "Couldn't find a matching update to download. Use the link below instead.";
                return;
            }

            installerPath = await UpdateInstaller.DownloadAsync(asset.Url);
            if (IsTapeInUse) // REC was pressed during the download
            {
                UpdateInstaller.TryDeleteFile(installerPath);
                UpdateInstallError = UpdateWaitsText;
                return;
            }

            UpdateInstaller.LaunchInstaller(installerPath);
            CloseRequested?.Invoke(this, EventArgs.Empty);
        }
        catch (Win32Exception e) when (e.NativeErrorCode == 1223) // ERROR_CANCELLED (user clicked "No" on UAC)
        {
            UpdateInstaller.TryDeleteFile(installerPath);
            // The user intentionally cancelled elevation; don't report an error.
        }
        catch (Exception e) when (e is HttpRequestException or IOException or Win32Exception or ArgumentException
                                      or OperationCanceledException)
        {
            UpdateInstaller.TryDeleteFile(installerPath);
            UpdateInstallError = "Couldn't download or run the update. Use the link below instead.";
        }
        finally
        {
            IsUpdating = false;
        }
    }

    private const string UpdateWaitsText = "The update closes WinDV, and the tape is in use. Try again when it is done.";

    private bool IsTapeInUse => IsCapturing || IsRunningTape || IsRecordingToTape;

    private bool CanInstallUpdate() => HasUpdate && IsInstalledCopy && !IsUpdating;

    private void ShowKnownUpdate()
    {
        string tag = _settings.LatestRelease;
        if (!_settings.CheckForUpdates || tag == _settings.DismissedRelease ||
            UpdateChecker.NewerThanCurrent(tag) is not Version newer)
        {
            return;
        }

        UpdateTitle = $"WinDV {newer.ToString(3)} is available";
        UpdateUri = UpdateChecker.ReleasePage(tag);
        HasUpdate = true;
    }

    // ------------------------------------------------------------------ Tool / device changes

    partial void OnSelectedToolChanged(Tool value)
    {
        _settings.SelectedTool = (int)value;
        if (!_suppressToolChange && _engine is not null)
        {
            _ = RunAsync(InitPipelineAsync, resetOnError: false);
        }
    }

    partial void OnCaptureFolderChanged(string value)
    {
        _lastDiskCheck = null;
        _settings.CaptureFolder = value;
    }

    partial void OnCaptureDeviceChanged(string oldValue, string newValue)
    {
        if (oldValue is not null && oldValue != newValue && IsCaptureTool && _engine is not null && newValue.Length > 0)
        {
            _ = RunAsync(InitPipelineAsync, resetOnError: false);
        }
    }

    // ------------------------------------------------------------------ Devices coming and going

    private void RestartDeviceTimer()
    {
        _deviceTimer.Stop();
        _deviceTimer.Start();
    }

    // A capture device arrived or went away (settled by _deviceTimer): connect
    // when the chosen camcorder appears, and let go of it when it disappears.
    private async Task OnDevicesChangedAsync()
    {
        if (_engine is null)
        {
            return;
        }

        if (IsBusy)
        {
            RestartDeviceTimer(); // look again once the current action is done
            return;
        }
        await RefreshDevicesAsync();

        string device = IsCaptureTool ? CaptureDevice : RecordDevice;
        if (device.Length == 0)
        {
            return;
        }

        bool present = _presentDevices.Contains(device);
        EngineState state = Engine.GetStatus().State;
        if (present && state == EngineState.Idle && IsCaptureTool)
        {
            await RunAsync(InitPipelineAsync, resetOnError: false);
        }
        else if (!present && state != EngineState.Idle && state != EngineState.Capturing) // a capture reconnects itself
        {
            await DisconnectAsync(state);
        }
    }

    // The device in use has gone (turned off or unplugged): stop what was
    // running, keeping what was captured so far, and wait for it to come back.
    private async Task DisconnectAsync(EngineState state)
    {
        // The reset below clears these.
        string loss = LossText(_status);
        (bool shown, string title, string text, InfoBarSeverity severity) =
            (HasError, ErrorTitle, ErrorMessage, ErrorSeverity);
        await RunAsync(async () =>
        {
            if (state is EngineState.Capturing or EngineState.Repairing or EngineState.Rewinding)
            {
                await Engine.CaptureStopAsync();
            }

            await Engine.ResetAsync();
            _waitingForDevice = IsCaptureTool;
        });
        if (HasError)
        {
            return; // stopping failed: that message says more
        }
        if (state == EngineState.Finished && shown)
        {
            ShowMessage(title, text, severity); // how the capture went matters more
            return;
        }

        string message = state switch
        {
            EngineState.Capturing => "The capture was stopped and the file saved. Turn the camcorder back on " +
                                     "and WinDV reconnects by itself; then press REC to carry on.",
            EngineState.Recording => "Recording to tape was stopped. Turn the camcorder back on, then press Play " +
                                     "to record again.",
            _ when IsCaptureTool => "Turn it back on and WinDV reconnects by itself.",
            _ => "Turn it back on before recording to tape.",
        };
        if (state == EngineState.Capturing)
        {
            if (loss.Length > 0)
            {
                message += $" Not everything arrived: {loss}. The report next to the files says where.";
            }
            message += ProblemNote();
        }
        bool interrupted = state is EngineState.Capturing or EngineState.Recording;
        ShowMessage("The camcorder was disconnected", message,
            interrupted ? InfoBarSeverity.Warning : InfoBarSeverity.Informational);
    }

    // ------------------------------------------------------------------ Transport commands

    private bool CanUseDeckButtons() => !IsBusy && !IsRunningTape && (IsRecordTool || CanControlDeck);
    private bool CanStop() => !IsBusy && (IsRecordTool || CanControlDeck || IsCapturing);
    private bool CanWind() => !IsBusy && !IsRunningTape && IsCaptureTool && CanControlDeck;
    private bool CanRec() => !IsBusy && IsCaptureTool && IsLive;
    private bool CanCaptureTape() => CanRec() && CanControlDeck && !IsCapturing && !IsRunningTape;

    [RelayCommand(CanExecute = nameof(CanUseDeckButtons))]
    private Task PlayAsync() => RunAsync(async () =>
    {
        if (IsCaptureTool)
        {
            await Engine.TransportAsync(DeckCommand.Play);
            _tapeHeld = false;
            return;
        }
        switch (_status.State)
        {
            case EngineState.RecordPaused:
                await Engine.RecordStartAsync();
                break;
            case EngineState.Recording:
                break;
            default: // idle or finished: start over with the current file list
                await BuildRecordAsync();
                await Engine.RecordStartAsync();
                break;
        }
    });

    [RelayCommand(CanExecute = nameof(CanUseDeckButtons))]
    private Task PauseAsync() => RunAsync(async () =>
    {
        if (IsCaptureTool)
        {
            bool plays = _status.DeckMode == DeckMode.Paused; // Pause again plays on
            await Engine.TransportAsync(DeckCommand.Pause);
            _tapeHeld = !plays;
            return;
        }
        switch (_status.State)
        {
            case EngineState.Recording:
                await Engine.RecordStopAsync();
                break;
            case EngineState.RecordPaused:
                await Engine.RecordStartAsync();
                break;
            default: // cue up the first frame without recording
                await BuildRecordAsync();
                break;
        }
    });

    [RelayCommand(CanExecute = nameof(CanStop))]
    private Task StopAsync() => RunAsync(async () =>
    {
        if (IsCaptureTool)
        {
            if (_status.State is EngineState.Capturing or EngineState.Repairing or EngineState.Rewinding)
            {
                await Engine.CaptureStopAsync();
            }

            await Engine.TransportAsync(DeckCommand.Stop);
            await LetGoOfMissingDeviceAsync();
            return;
        }
        await InitPipelineAsync();
    });

    [RelayCommand(CanExecute = nameof(CanWind))]
    private Task FastForwardAsync() => WindAsync(DeckCommand.FastForward);

    [RelayCommand(CanExecute = nameof(CanWind))]
    private Task RewindAsync() => WindAsync(DeckCommand.Rewind);

    private Task WindAsync(DeckCommand command) => RunAsync(async () =>
    {
        await Engine.TransportAsync(command);
        _tapeHeld = true;
    });

    [RelayCommand(CanExecute = nameof(CanRec))]
    private Task RecAsync() => RunAsync(async () =>
    {
        if (_status.State is EngineState.Capturing or EngineState.Repairing or EngineState.Rewinding)
        {
            await Engine.CaptureStopAsync();
            await LetGoOfMissingDeviceAsync();
            return;
        }
        if (_status.State is EngineState.Idle or EngineState.Finished)
        {
            await BuildCaptureAsync();
        }

        await StartCaptureAsync(0);
    });

    // A capture was stopped while the camcorder was away: wait for it to return.
    private async Task LetGoOfMissingDeviceAsync()
    {
        if (!_presentDevices.Contains(CaptureDevice))
        {
            await Engine.ResetAsync();
            _waitingForDevice = true;
        }
    }

    // The whole tape: wind back to the start, then capture.
    [RelayCommand(CanExecute = nameof(CanCaptureTape))]
    private Task CaptureTapeAsync() => RunAsync(async () =>
    {
        if (_status.State is EngineState.Idle or EngineState.Finished)
        {
            await BuildCaptureAsync();
        }

        await StartCaptureAsync(0, fromStart: true);
    });

    private bool CanStartRepair() => !IsBusy && CanRepair;

    [RelayCommand(CanExecute = nameof(CanStartRepair))]
    private Task RepairAsync() => RunAsync(() => Engine.RepairStartAsync());

    // ------------------------------------------------------------------ Pipeline

    private DvEngine Engine => _engine ?? throw new EngineException("The DV engine is not running.");

    // "InitVideo": capture shows the live picture straight away; record waits
    // until files are chosen and Play is pressed.
    private async Task InitPipelineAsync()
    {
        _exitOnFinish = false;
        _waitingForDevice = false;
        if (IsCaptureTool)
        {
            StatusText = "Connecting to the camcorder...";
            try
            {
                await BuildCaptureAsync();
            }
            catch (EngineException e) when (e.DeviceNotFound)
            {
                // Turned off or unplugged: not an error. The device watcher
                // connects as soon as it appears.
                _waitingForDevice = true;
            }
        }
        else
        {
            await Engine.ResetAsync();
        }
        UpdateStatus();
    }

    private async Task BuildCaptureAsync()
    {
        ApplyOptions();
        if (string.IsNullOrWhiteSpace(CaptureDevice))
        {
            throw new EngineException("Choose a DV device first.");
        }

        await Engine.BuildCaptureAsync(CaptureDevice);
    }

    // fileBase: folder and start of the file name, if not the ones from "Save to".
    private async Task StartCaptureAsync(long duration, bool fromStart = false, string? fileBase = null)
    {
        if (string.IsNullOrWhiteSpace(CaptureFolder) && fileBase is null)
        {
            throw new EngineException("Choose where to save the capture first.");
        }

        fileBase ??= CapturePath.FileBase(CaptureFolder) ?? throw new EngineException(
            @"""Save to"" must be a whole folder, such as D:\Video\Holiday. You can choose one with Browse.");
        _capturingTo = Path.GetDirectoryName(Path.GetFullPath(fileBase)) ?? "";

        if (!fromStart && _settings.DeckControl && CanControlDeckNow() && !IsTapeMoving())
        {
            await Engine.TransportAsync(DeckCommand.Play);
        }

        _tapeHeld = false;
        _fileProblem = "";
        StoreChoices();
        _settings.TrySave();
        await Engine.CaptureStartAsync(fileBase, _settings.DateTimeFormat, _settings.SuffixDigits, duration,
            fromStart);
    }

    private async Task BuildRecordAsync()
    {
        ApplyOptions();
        if (string.IsNullOrWhiteSpace(RecordFiles))
        {
            throw new EngineException("Choose the AVI files to record first.");
        }

        if (string.IsNullOrWhiteSpace(RecordDevice))
        {
            throw new EngineException("Choose a DV device first.");
        }

        string list = $"{_settings.AviPrefix}|{RecordFiles}|{_settings.AviSuffix}";
        await Engine.BuildRecordAsync(list, RecordDevice);
    }

    private bool CanControlDeckNow() => Engine.GetStatus().CanControlDeck;

    private bool IsTapeMoving() => Engine.GetStatus().DeckMode is DeckMode.Playing;

    private void ApplyOptions()
    {
        // On the capture tab the buttons drive the deck directly; "deck control"
        // then only means REC starts the tape (see StartCaptureAsync). Recording
        // to tape needs the engine to put the deck into record itself.
        _engine?.SetOptions(new EngineOptions(
            _settings.Type2Avi,
            _settings.DiscontinuityThreshold,
            _settings.MaxAviFrames,
            _settings.EveryNth,
            _settings.RecordPreview,
            DeckFollowsPipeline: IsRecordTool && _settings.DeckControl,
            _settings.SignalLossSeconds,
            PreviewVolume,
            PreviewMuted));
    }

    /// <summary>
    /// Runs one pipeline action at a time. On failure the pipeline is reset (as
    /// the original WinDV did) and the first error is shown.
    /// </summary>
    private async Task RunAsync(Func<Task> action, bool resetOnError = true)
    {
        if (_engine is null)
        {
            return;
        }

        await _busy.WaitAsync();
        IsBusy = true;
        try
        {
            DismissError();
            await action();
        }
        catch (EngineException e)
        {
            if (resetOnError)
            {
                try
                {
                    await InitPipelineAsync();
                }
                catch (EngineException)
                {
                    // Report the original problem, not the consequence.
                }
            }
            ShowError(e.Message);
        }
        finally
        {
            IsBusy = false;
            _busy.Release();
            UpdateStatus();
        }
    }

    private async Task OnEngineErrorAsync(string message)
    {
        await RunAsync(InitPipelineAsync, resetOnError: false);
        ShowError(message);
    }

    /// <summary>Shows a failure outside the pipeline, such as a dialog that didn't open.</summary>
    public void ReportProblem(string message) => ShowError(message);

    private void ReportFileProblem(string message)
    {
        _fileProblem = message;
        bool finished = HasError && _lastState == EngineState.Finished; // "Capture finished" is already there
        ShowMessage(finished ? ErrorTitle : "Check the captured files", finished ? $"{ErrorMessage} {message}" : message,
            InfoBarSeverity.Warning);
    }

    private string ProblemNote() => _fileProblem.Length > 0 ? $" {_fileProblem}" : "";

    private void ShowError(string message) =>
        ShowMessage("Something went wrong", message, InfoBarSeverity.Error);

    private void ShowMessage(string title, string message, InfoBarSeverity severity)
    {
        ErrorTitle = title;
        ErrorMessage = message;
        ErrorSeverity = severity;
        HasError = true;
        UpdateStatus();
    }

    // A capture or recording just ended by itself: say why, once.
    private void AnnounceStop(StopReason reason)
    {
        if ((reason is StopReason.SignalLost or StopReason.TapeStopped) && _settings.AutoRepair && !_exitOnFinish &&
            !_tapeHeld && _status.Repairable > 0 && _status.CanControlDeck)
        {
            string loss = LossText(_status);
            _ = StartAutoRepairAsync(loss);
            return;
        }

        if (reason == StopReason.SignalLost && IsCaptureTool && !_exitOnFinish &&
            !_presentDevices.Contains(CaptureDevice))
        {
            _ = DisconnectAsync(EngineState.Capturing);
            return;
        }

        switch (reason)
        {
            case StopReason.RewindFailed:
                ShowMessage("The tape was not rewound", "The camcorder did not follow, or it took too long, so " +
                    "nothing was captured. Rewind the tape on the camcorder itself, then press REC.",
                    InfoBarSeverity.Warning);
                break;
            case StopReason.RepairDone:
                ShowMessage("Repair finished", (_status.Missing > 0
                        ? $"Some frames could not be read from the tape: {LossText(_status)}. The report says where."
                        : "All missing parts were captured again. Keep the files with 'repair' in the name " +
                          "together with the others.") + ProblemNote(),
                    LossSeverity());
                break;
            case StopReason.RepairFailed:
                ShowMessage("Repair stopped", "The camcorder did not follow, or it took too long. Still missing: " +
                    $"{LossText(_status)}. Your capture is saved; the report says what is missing." + ProblemNote(),
                    InfoBarSeverity.Warning);
                break;
            case StopReason.SignalLost:
                ShowMessage("Capture finished", "No more video arrived (end of the tape?), so the capture was stopped " +
                    "and the file saved." + LossNote(),
                    LossSeverity());
                break;
            case StopReason.TapeStopped:
                ShowMessage("Capture finished", "The tape has stopped or is blank, so the capture was stopped " +
                    "and the file saved." + LossNote(), LossSeverity());
                break;
            case StopReason.DiskFull:
                ShowMessage("Capture stopped: the disk is almost full",
                    "The capture was stopped and the file saved before the disk filled up. Free up some space, " +
                    "or choose another drive, then press REC to continue." + ProblemNote(), InfoBarSeverity.Warning);
                break;
        }
    }

    private async Task StartAutoRepairAsync(string loss)
    {
        await RunAsync(() => Engine.RepairStartAsync());
        if (!HasError)
        {
            ShowMessage("Repairing", $"The capture is saved, but not everything arrived: {loss}. WinDV is now " +
                "rewinding the tape to capture those parts again. Press Stop to end this." + ProblemNote(),
                _fileProblem.Length > 0 ? InfoBarSeverity.Warning : InfoBarSeverity.Informational);
        }
    }

    private string LossNote()
    {
        string loss = LossText(_status);
        return (loss.Length > 0
            ? $" Not everything arrived: {loss}. The report next to the files says where."
            : " No missing frames were found.") + ProblemNote();
    }

    private InfoBarSeverity LossSeverity() =>
        LossText(_status).Length + _fileProblem.Length > 0 ? InfoBarSeverity.Warning : InfoBarSeverity.Success;

    // What this capture lost, or the last one until REC is pressed again; "" if nothing.
    private static string LossText(EngineStatus s)
    {
        if (s.State is not (EngineState.Capturing or EngineState.CapturePaused or EngineState.Finished
            or EngineState.Repairing))
        {
            return "";
        }

        var parts = new List<string>();
        if (s.Missing > 0)
        {
            parts.Add($"{s.Missing} frames missing in {s.Gaps} places");
        }
        if (s.Dropped > 0)
        {
            parts.Add($"{s.Dropped} dropped");
        }

        return string.Join(", ", parts);
    }

    // ------------------------------------------------------------------ Status

    private void UpdateStatus()
    {
        if (_engine is null)
        {
            return;
        }

        _status = _engine.GetStatus();
        var s = _status;

        HasPicture = s.State != EngineState.Idle;
        UpdateSignal(s);
        IsLive = s.State is EngineState.CapturePaused or EngineState.Capturing or EngineState.Finished
            or EngineState.Repairing or EngineState.Rewinding;
        IsCapturing = s.State == EngineState.Capturing;
        IsRecordingToTape = s.State == EngineState.Recording;
        IsRunningTape = s.State is EngineState.Repairing or EngineState.Rewinding;
        CanRepair = IsCaptureTool && s.CanControlDeck && s.Repairable > 0 &&
                    (s.State is EngineState.CapturePaused or EngineState.Finished);
        CanControlDeck = s.CanControlDeck;
        IsPlaying = s.DeckMode == DeckMode.Playing || s.State == EngineState.Recording;
        IsPaused = s.DeckMode == DeckMode.Paused || s.State == EngineState.RecordPaused;
        IsGoingForward = s.DeckMode is DeckMode.FastForward or DeckMode.CueForward;
        IsGoingBackward = s.DeckMode is DeckMode.Rewind or DeckMode.CueReverse;

        Timecode = FormatTimecode(s.State == EngineState.Idle ? -1 : s.Time);
        RecordedAt = s.DvTime > 0
            ? DateTimeOffset.FromUnixTimeSeconds(s.DvTime).ToLocalTime().ToString("G")
            : "";
        DeckText = s.State == EngineState.Idle ? "" : DeckModeText(s);
        DroppedText = LossText(s);
        IsQueueVisible = s.State is EngineState.Capturing or EngineState.Recording or EngineState.RecordPaused;
        QueueFill = s.QueueCapacity > 0 ? 100.0 * s.QueueLoad / s.QueueCapacity : 0;
        UpdateFileFrameProgress(s);
        if (!IsBusy || s.State != EngineState.Idle)
        {
            StatusText = StateText(s);
        }

        UpdateDiskSpace();

        // Update _lastState first: AnnounceStop -> ShowMessage calls back in here.
        bool justFinished = s.State == EngineState.Finished && _lastState != EngineState.Finished;
        _lastState = s.State;
        if (justFinished)
        {
            AnnounceStop(s.StopReason);
        }

        if (s.State == EngineState.Finished && _exitOnFinish)
        {
            _exitOnFinish = false;
            CloseRequested?.Invoke(this, EventArgs.Empty);
        }
    }

    // Frames toward the "max frames per file" limit, and roughly how long is
    // left, estimated from this session's own average frame duration
    // (s.Time is a REFERENCE_TIME in 100 ns units, i.e. exactly a TimeSpan tick).
    private void UpdateFileFrameProgress(EngineStatus s)
    {
        if (s.State != EngineState.Capturing || s.FileFrameCount < 0 || _settings.MaxAviFrames <= 0)
        {
            FileFrameFill = 0;
            FileFrameText = "";
            return;
        }

        int max = _settings.MaxAviFrames;
        FileFrameFill = 100.0 * Math.Min(s.FileFrameCount, max) / max;
        string text = $"{s.FileFrameCount:N0} / {max:N0}";
        if (s.Counter > 0)
        {
            double ticksPerFrame = (double)s.Time / s.Counter;
            long remainingFrames = (long)Math.Max(0, max - s.FileFrameCount) * Math.Max(_settings.EveryNth, 1);
            text += $" · ~{FormatFileEta(TimeSpan.FromTicks((long)(ticksPerFrame * remainingFrames)))} left";
        }
        FileFrameText = text;
    }

    private static string FormatFileEta(TimeSpan t) =>
        t.TotalHours >= 1 ? $"{(int)t.TotalHours}h {t.Minutes}m" : $"{t.Minutes}m {t.Seconds}s";

    private int _lastFrames;
    private long _lastFrameTick;

    // A signal is present while the frame count keeps moving; allow a second
    // of silence before saying otherwise, so a status poll between frames
    // doesn't flicker.
    private void UpdateSignal(EngineStatus s)
    {
        long now = Environment.TickCount64;
        if (s.FramesReceived != _lastFrames)
        {
            _lastFrames = s.FramesReceived;
            _lastFrameTick = now;
        }
        bool live = s.State != EngineState.Idle;
        HasSignal = live && s.FramesReceived > 0 && now - _lastFrameTick < 1000;
        SignalText = !live ? "" : HasSignal ? "Signal" : "No signal";
    }

    private string StateText(EngineStatus s) => s.State switch
    {
        EngineState.CapturePaused => "Live. Press REC to capture.",
        EngineState.Capturing when s.IsResuming => "The video stopped: waiting for it to go on",
        EngineState.Capturing => $"Capturing to {_capturingTo}",
        EngineState.Rewinding => "Rewinding to the start of the tape, then capturing",
        EngineState.Repairing when s.RepairStretch <= 0 => "Rewinding to the start of the tape, then repairing",
        EngineState.Repairing => $"Repairing missing parts: {s.RepairStretch} of {s.RepairStretches}",
        EngineState.RecordPaused => "Ready. Press Play to record to tape.",
        EngineState.Recording => "Recording to tape",
        EngineState.Finished => s.StopReason switch
        {
            StopReason.Duration => "Finished: captured the requested length",
            StopReason.EndOfFiles => "Finished: all files recorded to tape",
            StopReason.SignalLost => "Finished: the signal ended",
            StopReason.TapeStopped => "Finished: the tape stopped",
            StopReason.DiskFull => "Stopped: the disk is almost full",
            StopReason.RepairDone => "Finished: the repair is done",
            StopReason.RepairFailed => "The repair was stopped",
            StopReason.RewindFailed => "The tape was not rewound",
            _ => "Finished",
        },
        _ when !IsCaptureTool => "Choose AVI files, then press Play to record them to tape.",
        _ when _waitingForDevice => "Not connected. Turn the camcorder on in VTR (playback) mode.",
        _ => "Not connected",
    };

    private EngineState _lastState;
    private long? _lastDiskCheck; // null: check at the next poll

    // DV is about 3.6 MB/s of video and audio; type-2 AVIs carry the audio a
    // second time. Every Nth frame divides the rate.
    private const double DvBytesPerSecond = 3_800_000;
    private static readonly TimeSpan DiskCheckInterval = TimeSpan.FromSeconds(2);

    // Free space where captures go, and roughly how much DV fits. Only shown on
    // the capture tab; checked every couple of seconds, not on every poll.
    private void UpdateDiskSpace()
    {
        if (!IsCaptureTool)
        {
            DiskText = "";
            return;
        }
        long now = Environment.TickCount64;
        if (_lastDiskCheck is { } last && now - last < DiskCheckInterval.TotalMilliseconds)
        {
            return;
        }

        _lastDiskCheck = now;

        long? free = FreeBytesFor(CapturePath.Clean(CaptureFolder));
        if (free is null)
        {
            DiskText = "";
            return;
        }
        double bytesPerSecond = DvBytesPerSecond / Math.Max(_settings.EveryNth, 1);
        var left = TimeSpan.FromSeconds(Math.Max(0, (free.Value - ReserveBytes) / bytesPerSecond));
        DiskText = $"{FormatBytes(free.Value)} free, {FormatDuration(left)} of DV";
        IsDiskLow = left < TimeSpan.FromMinutes(15);
    }

    // Matches windv::kDiskReserveBytes: the engine stops capturing below it.
    private const long ReserveBytes = 256L * 1024 * 1024;

    private static long? FreeBytesFor(string folder)
    {
        try
        {
            string? dir = Path.GetFullPath(folder.Length > 0 ? folder : ".");
            // The capture folder may not exist yet; ask about the nearest one that does.
            while (dir is not null && !Directory.Exists(dir))
            {
                dir = Path.GetDirectoryName(dir);
            }

            if (dir is not null && NativeMethods.GetDiskFreeSpaceEx(dir, out ulong freeBytes, out _, out _))
            {
                return (long)Math.Min(freeBytes, (ulong)long.MaxValue);
            }

            return null;
        }
        catch (Exception e) when (e is ArgumentException or IOException or UnauthorizedAccessException
                                      or NotSupportedException)
        {
            return null; // an unresolvable path or a half-typed name: just don't show it
        }
    }

    private static string FormatBytes(long bytes) => bytes switch
    {
        >= 1L << 40 => $"{bytes / (double)(1L << 40):0.0} TB",
        >= 1L << 30 => $"{bytes / (double)(1L << 30):0} GB",
        _ => $"{bytes / (double)(1L << 20):0} MB",
    };

    private static string FormatDuration(TimeSpan span) =>
        span.TotalHours >= 1 ? $"about {span.TotalHours:0} h" : $"about {Math.Floor(span.TotalMinutes):0} min";

    private static string DeckModeText(EngineStatus s)
    {
        if (!s.CanControlDeck)
        {
            return "No deck control";
        }

        return s.DeckMode switch
        {
            DeckMode.Stopped => "Stopped",
            DeckMode.Playing => "Playing",
            DeckMode.Paused => "Paused",
            DeckMode.FastForward => "Fast forward",
            DeckMode.Rewind => "Rewind",
            DeckMode.CueForward => "Cue forward",
            DeckMode.CueReverse => "Cue reverse",
            DeckMode.Recording => "Recording",
            DeckMode.RecordPaused => "Record pause",
            _ => "",
        };
    }

    /// <summary>h:mm:ss.t from 100 ns units; blank when there is no position.</summary>
    public static string FormatTimecode(long time)
    {
        if (time < 0)
        {
            return "-:--:--.-";
        }

        long tenths = time / 1_000_000;
        return $"{tenths / 36000}:{tenths / 600 % 60:00}:{tenths / 10 % 60:00}.{tenths % 10}";
    }
}

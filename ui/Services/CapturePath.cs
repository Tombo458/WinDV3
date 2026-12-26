namespace WinDV.Services;

/// <summary>
/// "Save to" is the folder captures go to. The engine wants a folder plus the start of
/// the file name; that is the folder's own name, so D:\Tapes\Holiday gives
/// D:\Tapes\Holiday\Holiday.10-07-22_16-21.00.avi.
/// </summary>
public static class CapturePath
{
    /// <summary>What was typed or pasted, without quotes, spaces around it or a separator at the end.</summary>
    public static string Clean(string folder)
    {
        string text = folder.Trim().Trim('"').Trim();
        return Path.IsPathFullyQualified(text) ? Path.TrimEndingDirectorySeparator(Path.GetFullPath(text)) : text;
    }

    /// <summary>The engine's file base for this folder, or null if it isn't a whole path.</summary>
    public static string? FileBase(string folder)
    {
        string path = Clean(folder);
        if (!Path.IsPathFullyQualified(path))
        {
            return null;
        }

        string name = path == Path.GetPathRoot(path) ? "" : Path.GetFileName(path);
        return Path.Combine(path, name.Length > 0 ? name : "capture");
    }

    /// <summary>
    /// The folder for a "Save to" of an older version, which was a folder plus the start
    /// of the file name. Many took it for a folder, so D:\Holiday becomes just that,
    /// and so does a folder that is there.
    /// </summary>
    public static string FromFileBase(string fileBase)
    {
        string path = Clean(fileBase);
        if (!Path.IsPathFullyQualified(path))
        {
            return "";
        }

        string? folder = Path.GetDirectoryName(path);
        return folder is null || Directory.Exists(path) || folder == Path.GetPathRoot(folder) ? path : folder;
    }
}

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Reflection;
using System.Security.Cryptography;
using System.Threading;
using System.Web.Script.Serialization;
using System.Windows.Forms;

internal static class PrismShadeBootstrap
{
   private static readonly string[] Required = {
      "PrismShade.exe", "overlay.exe", "injector.exe", "PrismShade.addon",
      "PrismShadeRuntime.dll", "prismshade-injector.exe", "prismshade-depth.exe",
      "prismshade-depth-host.exe", "PrismShadeLoaderControl.dll", "PrismShadeLoaderReject.dll",
      "dxgi.dll", "WebView2Loader.dll", "vcruntime140.dll", "vcruntime140_1.dll",
      "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "PrismShadeEngine.ini",
      "PrismShadePreset.ini", "prismshade-shaders/Shaders/PrismShadeColor.fx",
      "fonts/Jua-Latin.ttf", "fonts/Jua-OFL.txt"
   };
   private static readonly JavaScriptSerializer Json = new JavaScriptSerializer();

   public sealed class Manifest
   {
      public string build_id { get; set; }
      public Dictionary<string, string> sha256 { get; set; }
   }

   [STAThread]
   private static int Main(string[] args)
   {
      string root = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "PrismShade");
      bool prepareOnly = args.Length == 1 && args[0] == "--prepare-only";
      try {
         if (args.Length != 0 && !prepareOnly) throw new InvalidOperationException("Unknown PrismShade launch option.");
         Directory.CreateDirectory(root);
         string kit;
         using (FileStream gate = AcquireLock(Path.Combine(root, "prepare.lock"))) {
            using (Stream payload = Assembly.GetExecutingAssembly().GetManifestResourceStream("PrismShade.Payload.zip")) {
               if (payload == null || Hash(payload) != BundleInfo.ArchiveSha256) throw new InvalidDataException("The embedded PrismShade package is damaged.");
               payload.Position = 0;
               using (ZipArchive archive = new ZipArchive(payload, ZipArchiveMode.Read)) {
                  Manifest manifest = ReadManifest(archive);
                  string version = manifest.build_id + "-" + BundleInfo.ArchiveSha256.Substring(0, 12);
                  string versions = Path.Combine(root, "Versions");
                  Directory.CreateDirectory(versions);
                  kit = Path.Combine(versions, version);
                  if (!Verify(kit, manifest)) Prepare(archive, manifest, root, versions, kit);
                  File.WriteAllText(Path.Combine(root, "active-kit.txt"), kit);
               }
            }
         }
         int childId = 0;
         if (!prepareOnly) {
            ProcessStartInfo start = new ProcessStartInfo(Path.Combine(kit, "PrismShade.exe"));
            start.WorkingDirectory = kit;
            start.UseShellExecute = false;
            start.EnvironmentVariables["PRISMSHADE_BUNDLED_KIT"] = kit;
            using (Process child = Process.Start(start)) {
               if (child == null) throw new InvalidOperationException("PrismShade could not be opened.");
               childId = child.Id;
            }
         }
         File.WriteAllText(Path.Combine(root, "bootstrap-last-run.json"), Json.Serialize(new { success = true, kit = kit, launcherPid = childId, preparedOnly = prepareOnly, archiveSha256 = BundleInfo.ArchiveSha256 }));
         return 0;
      } catch (Exception error) {
         try {
            Directory.CreateDirectory(root);
            File.WriteAllText(Path.Combine(root, "bootstrap-last-run.json"), Json.Serialize(new { success = false, error = error.ToString() }));
         } catch { }
         if (!prepareOnly) MessageBox.Show("PrismShade could not start.\n\n" + error.Message + "\n\nDetails: " + Path.Combine(root, "bootstrap-last-run.json"), "PrismShade", MessageBoxButtons.OK, MessageBoxIcon.Error);
         return 1;
      }
   }

   private static FileStream AcquireLock(string path)
   {
      DateTime until = DateTime.UtcNow.AddSeconds(120);
      while (true) {
         try { return new FileStream(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None); }
         catch (IOException) {
            if (DateTime.UtcNow >= until) throw new IOException("Another PrismShade launch is still preparing. Try again when it finishes.");
            Thread.Sleep(100);
         }
      }
   }

   private static Manifest ReadManifest(ZipArchive archive)
   {
      ZipArchiveEntry entry = archive.GetEntry("PrismShade/manifest.json");
      if (entry == null || entry.Length > 65536) throw new InvalidDataException("The package manifest is missing or invalid.");
      Manifest manifest;
      using (StreamReader reader = new StreamReader(entry.Open())) manifest = Json.Deserialize<Manifest>(reader.ReadToEnd());
      if (manifest == null || String.IsNullOrEmpty(manifest.build_id) || manifest.build_id.Any(c => !(Char.IsLetterOrDigit(c) || c == '-' || c == '_')) || manifest.sha256 == null || !new HashSet<string>(manifest.sha256.Keys).SetEquals(Required)) throw new InvalidDataException("The package manifest does not describe a complete PrismShade kit.");
      HashSet<string> seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
      long size = 0;
      foreach (ZipArchiveEntry file in archive.Entries) {
         if (file.FullName.EndsWith("/", StringComparison.Ordinal)) continue;
         if (!file.FullName.StartsWith("PrismShade/", StringComparison.Ordinal)) throw new InvalidDataException("The package has an unexpected path.");
         string relative = file.FullName.Substring("PrismShade/".Length);
         bool known = relative == "manifest.json" || Required.Contains(relative, StringComparer.Ordinal);
         if (!known || !seen.Add(relative) || file.Length > 64L * 1024 * 1024) throw new InvalidDataException("The package has an invalid or duplicate file.");
         if (((file.ExternalAttributes >> 16) & 0xF000) == 0xA000) throw new InvalidDataException("The package contains a symbolic link.");
         size += file.Length;
         if (size > 512L * 1024 * 1024) throw new InvalidDataException("The package is too large.");
      }
      if (seen.Count != Required.Length + 1) throw new InvalidDataException("The package is incomplete.");
      return manifest;
   }

   private static bool Verify(string kit, Manifest manifest)
   {
      if (!Directory.Exists(kit) || (File.GetAttributes(kit) & FileAttributes.ReparsePoint) != 0) return false;
      foreach (KeyValuePair<string, string> file in manifest.sha256) {
         string path = Path.Combine(kit, file.Key.Replace('/', Path.DirectorySeparatorChar));
         if (!File.Exists(path) || (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0) return false;
         if (file.Key.EndsWith(".ini", StringComparison.OrdinalIgnoreCase)) continue;
         using (FileStream stream = File.OpenRead(path)) if (Hash(stream) != file.Value) return false;
      }
      return true;
   }

   private static void Prepare(ZipArchive archive, Manifest manifest, string root, string versions, string kit)
   {
      string staging = Path.Combine(versions, ".preparing-" + Guid.NewGuid().ToString("N"));
      Directory.CreateDirectory(staging);
      try {
         foreach (string relative in Required.Concat(new[] { "manifest.json" })) {
            ZipArchiveEntry file = archive.GetEntry("PrismShade/" + relative);
            string path = Path.Combine(staging, relative.Replace('/', Path.DirectorySeparatorChar));
            Directory.CreateDirectory(Path.GetDirectoryName(path));
            using (Stream input = file.Open())
            using (FileStream output = new FileStream(path, FileMode.CreateNew, FileAccess.Write, FileShare.None)) input.CopyTo(output);
            if (relative != "manifest.json") using (FileStream check = File.OpenRead(path)) if (Hash(check) != manifest.sha256[relative]) throw new InvalidDataException("Package verification failed: " + relative);
         }
         string previous = Directory.Exists(kit) ? kit : PreviousKit(root, versions);
         if (previous != null) CopyState(previous, staging);
         string backup = null;
         if (Directory.Exists(kit)) {
            backup = kit + ".previous-" + Guid.NewGuid().ToString("N");
            Directory.Move(kit, backup);
         }
         try { Directory.Move(staging, kit); }
         catch {
            if (backup != null && !Directory.Exists(kit)) Directory.Move(backup, kit);
            throw;
         }
         if (backup != null) try { Directory.Delete(backup, true); } catch (IOException) { } catch (UnauthorizedAccessException) { }
      } finally {
         if (Directory.Exists(staging)) try { Directory.Delete(staging, true); } catch (IOException) { } catch (UnauthorizedAccessException) { }
      }
   }

   private static string PreviousKit(string root, string versions)
   {
      string pointer = Path.Combine(root, "active-kit.txt");
      if (!File.Exists(pointer)) return null;
      string previous = Path.GetFullPath(File.ReadAllText(pointer).Trim());
      string allowed = Path.GetFullPath(versions) + Path.DirectorySeparatorChar;
      return previous.StartsWith(allowed, StringComparison.OrdinalIgnoreCase) && Directory.Exists(previous) ? previous : null;
   }

   private static void CopyState(string previous, string staging)
   {
      foreach (string file in Directory.GetFiles(previous, "*.ini")) {
         if ((File.GetAttributes(file) & FileAttributes.ReparsePoint) == 0) File.Copy(file, Path.Combine(staging, Path.GetFileName(file)), true);
      }
      foreach (string folder in new[] { "prismshade-presets", "prismshade-shaders/Shaders/Community", "prismshade-shaders/Textures/Community", "prismshade-shaders/Licenses/Community" }) {
         string source = Path.Combine(previous, folder.Replace('/', Path.DirectorySeparatorChar));
         if (Directory.Exists(source)) CopyDirectory(source, Path.Combine(staging, folder.Replace('/', Path.DirectorySeparatorChar)));
      }
   }

   private static void CopyDirectory(string source, string destination)
   {
      if ((File.GetAttributes(source) & FileAttributes.ReparsePoint) != 0) return;
      Directory.CreateDirectory(destination);
      foreach (string file in Directory.GetFiles(source)) if ((File.GetAttributes(file) & FileAttributes.ReparsePoint) == 0) File.Copy(file, Path.Combine(destination, Path.GetFileName(file)), true);
      foreach (string directory in Directory.GetDirectories(source)) CopyDirectory(directory, Path.Combine(destination, Path.GetFileName(directory)));
   }

   private static string Hash(Stream stream)
   {
      using (SHA256 algorithm = SHA256.Create()) return BitConverter.ToString(algorithm.ComputeHash(stream)).Replace("-", "").ToLowerInvariant();
   }
}

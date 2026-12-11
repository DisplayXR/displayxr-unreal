// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

using EpicGames.Core;
using Microsoft.Extensions.Logging;
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using UnrealBuildTool;

public class DisplayXRCore : ModuleRules
{
	public DisplayXRCore(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

		CppCompileWarningSettings.UndefinedIdentifierWarningLevel = WarningLevel.Off;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"HeadMountedDisplay",
			"XRBase",
			"InputCore",
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"RHI",
			"RHICore",
			"D3D12RHI",
			"RenderCore",
			"Renderer",
			"Slate",
			"SlateCore",
			"ApplicationCore",
			"Projects",
			"Json",
			"JsonUtilities",
			"ImageWrapper",
		});

		// D3D12 headers for compositor GPU copy
		AddEngineThirdPartyPrivateStaticDependencies(Target, "DX12");

		// All platforms use our bundled OpenXR headers (no UE OpenXR dependency)
		PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "Private", "Native"));

		// NOTE: no displayxr-common / displayxr::math include path — the runtime
		// owns the view math via XR_DXR_view_rig (#396 W7, ADR-024). Do not
		// re-add it; see the no-vendored-math drift guard.

		AddAppManifest(Target);
	}

	// -------------------------------------------------------------------------
	// DisplayXR app manifest (#5)
	//
	// A DisplayXR workspace controller (the DisplayXR Shell is the reference)
	// lists an app only through a manifest: "<exe>.displayxr.json" next to the
	// executable (sidecar mode), or a copy carrying "exe_path" in
	// %LOCALAPPDATA%\DisplayXR\apps\ (registered mode). Spec: displayxr-runtime
	// docs/specs/runtime/displayxr-app-manifest.md.
	//
	// The sidecar is made here, while UBT sets up a Win64 game build, so every
	// package carries it: editor Package Project and RunUAT BuildCookRun alike.
	//  - Inputs are tracked files only: the DisplayXR Manifest settings in the
	//    project's Editor config (Config/DefaultEditor.ini) and the icon PNGs the
	//    editor exports to Config/DisplayXR/ (UBT cannot read texture assets).
	//  - The JSON goes to Intermediate/DisplayXR/ and is a runtime dependency next
	//    to the target's executable: UBT copies it to Binaries/Win64 and UAT
	//    stages it next to the real exe (<Stage>/<Project>/Binaries/Win64), the
	//    process that opens the OpenXR session. The bootstrap exe at the stage
	//    root gets no manifest; launchers should start the real exe.
	//  - Those inputs are makefile dependencies, so a settings change re-runs
	//    this on the next build. A PNG the editor exports later is caught through
	//    Intermediate/DisplayXR/icons.stamp, which the editor touches on export.
	// The Shell reads sidecars only in its own folders, so a package is listed
	// once it is registered. Registered mode needs the final install path, so it
	// stays an opt-in step after packaging (Scripts/RegisterApp.py,
	// Scripts/PackageApp.py) or an installer's job.
	// -------------------------------------------------------------------------

	private const string ManifestSection = "/Script/DisplayXREditor.DisplayXRManifestSettings";

	private void AddAppManifest(ReadOnlyTargetRules Target)
	{
		// Packaged Windows games only: workspace controllers launch neither the
		// editor nor servers.
		if (Target.Platform != UnrealTargetPlatform.Win64 || Target.ProjectFile == null
			|| (Target.Type != TargetType.Game && Target.Type != TargetType.Client))
		{
			return;
		}

		string ExeName = GetExecutableBaseName(Target);
		if (ExeName == null)
		{
			Logger.LogInformation("DisplayXR: no app manifest for target {Target} (not a single x64 executable).", Target.Name);
			return;
		}

		try
		{
			DirectoryReference ProjectDir = Target.ProjectFile.Directory;
			ConfigHierarchy Ini = ConfigCache.ReadHierarchy(ConfigHierarchyType.Editor, ProjectDir, Target.Platform);
			foreach (FileReference IniFile in Ini.FileReferences)
			{
				ExternalDependencies.Add(IniFile.FullName);
			}

			Func<string, string> Get = Key =>
				Ini.TryGetValue(ManifestSection, Key, out string Value) ? UnescapeIniValue(Value).Trim() : "";

			// Icons: the editor exports the Icon / Icon3D textures here (tracked).
			// Only existing PNGs are makefile dependencies: UBT reads a missing one
			// as deleted and redoes this pass on every build. An export that adds
			// a PNG later touches the stamp instead, which therefore must exist.
			FileReference IconStamp = FileReference.Combine(ProjectDir, "Intermediate", "DisplayXR", "icons.stamp");
			if (!FileReference.Exists(IconStamp))
			{
				WriteIfChanged(IconStamp, "");
			}
			ExternalDependencies.Add(IconStamp.FullName);

			DirectoryReference IconDir = DirectoryReference.Combine(ProjectDir, "Config", "DisplayXR");
			FileReference IconPng = FileReference.Combine(IconDir, "Icon.png");
			FileReference Icon3DPng = FileReference.Combine(IconDir, "Icon3D.png");
			bool bIcon = UseIcon(Get("Icon"), IconPng, "Icon");
			bool bIcon3D = UseIcon(Get("Icon3D"), Icon3DPng, "Icon3D");
			if (bIcon3D && !bIcon)
			{
				// Spec §6: icon_3d without icon rejects the whole manifest.
				Logger.LogWarning("DisplayXR: the manifest's 3D icon needs the 2D icon as well; packaging without the 3D icon.");
				bIcon3D = false;
			}

			string IconName = ExeName + ".png";
			string Icon3DName = ExeName + "_sbs.png";
			string Json = BuildManifestJson(Get, Target.ProjectFile.GetFileNameWithoutAnyExtensions(),
				bIcon ? IconName : null, bIcon3D ? Icon3DName : null, Logger);

			FileReference JsonFile = FileReference.Combine(ProjectDir, "Intermediate", "DisplayXR", Target.Platform.ToString(), ExeName + ".displayxr.json");
			WriteIfChanged(JsonFile, Json);
			ExternalDependencies.Add(JsonFile.FullName);

			RuntimeDependencies.Add("$(TargetOutputDir)/" + ExeName + ".displayxr.json", JsonFile.FullName, StagedFileType.NonUFS);
			if (bIcon)
			{
				RuntimeDependencies.Add("$(TargetOutputDir)/" + IconName, IconPng.FullName, StagedFileType.NonUFS);
			}
			if (bIcon3D)
			{
				RuntimeDependencies.Add("$(TargetOutputDir)/" + Icon3DName, Icon3DPng.FullName, StagedFileType.NonUFS);
			}

			Logger.LogInformation("DisplayXR: app manifest {Manifest} will be staged next to {Exe}.exe", JsonFile.GetFileName(), ExeName);
		}
		catch (Exception Ex) when (Ex is IOException || Ex is UnauthorizedAccessException)
		{
			// Never fail the game build over launcher metadata.
			Logger.LogWarning("DisplayXR: could not write the app manifest for {Exe}.exe: {Message}", ExeName, Ex.Message);
		}
	}

	// Base name of the target's executable, as UEBuildTarget.MakeBinaryFileName
	// builds it; null when it is not a single x64 Windows executable.
	private static string GetExecutableBaseName(ReadOnlyTargetRules Target)
	{
		if (Target.bShouldCompileAsDLL || Target.LinkType != TargetLinkType.Monolithic
			|| Target.Architectures.bIsMultiArch || !Target.Architectures.Contains(UnrealArch.X64))
		{
			return null;
		}
		if (!String.IsNullOrEmpty(Target.OutputFile))
		{
			return Path.GetFileNameWithoutExtension(Target.OutputFile);
		}
		string Name = Target.Name;
		if (Target.Configuration != Target.UndecoratedConfiguration)
		{
			Name += Target.DecoratedSeparator + Target.Platform.ToString() + Target.DecoratedSeparator + Target.Configuration.ToString();
		}
		return Name;
	}

	private bool UseIcon(string Setting, FileReference Png, string Key)
	{
		if (Setting.Length == 0 || Setting == "None")
		{
			return false;
		}
		if (!FileReference.Exists(Png))
		{
			Logger.LogWarning("DisplayXR: the manifest {Key} is set but {Png} does not exist; packaging without it. " +
				"Open the editor (Project Settings > Plugins > DisplayXR Manifest > Export Icons Now) and commit the PNG.", Key, Png);
			return false;
		}
		ExternalDependencies.Add(Png.FullName);
		return true;
	}

	private static string BuildManifestJson(Func<string, string> Get, string ProjectName, string IconName, string Icon3DName, ILogger Logger)
	{
		// Spec §3.1: name is 1-64 characters.
		string Name = Get("AppName");
		if (Name.Length == 0)
		{
			Name = ProjectName;
		}
		if (Name.Length > 64)
		{
			Logger.LogWarning("DisplayXR: AppName is longer than 64 characters; the manifest uses the first 64.");
			Name = Name.Substring(0, 64);
		}

		string Category = Get("Category").ToLowerInvariant(); // App|Demo|Test|Tool
		string DisplayMode = Get("DisplayMode");
		string Description = Get("Description");
		if (Description.Length > 256)
		{
			Description = Description.Substring(0, 256);
		}
		string Layout = Get("Icon3DLayout") switch
		{
			"SbsRl" => "sbs-rl",
			"Tb" => "tb",
			"Bt" => "bt",
			_ => "sbs-lr",
		};

		// Optional fields are written only when they differ from the spec default.
		List<KeyValuePair<string, object>> Fields = new List<KeyValuePair<string, object>>
		{
			new KeyValuePair<string, object>("schema_version", 1),
			new KeyValuePair<string, object>("name", Name),
		};
		// Spec §3.4: a stable machine id. The project name does not change when
		// the display name does.
		string Id = MakeAppId(ProjectName);
		if (Id.Length > 0)
		{
			Fields.Add(new KeyValuePair<string, object>("id", Id));
		}
		Fields.Add(new KeyValuePair<string, object>("type", "3d"));
		if (Category.Length > 0 && Category != "app")
		{
			Fields.Add(new KeyValuePair<string, object>("category", Category));
		}
		if (DisplayMode.Length > 0 && DisplayMode != "auto")
		{
			Fields.Add(new KeyValuePair<string, object>("display_mode", DisplayMode));
		}
		if (Description.Length > 0)
		{
			Fields.Add(new KeyValuePair<string, object>("description", Description));
		}
		if (IconName != null)
		{
			Fields.Add(new KeyValuePair<string, object>("icon", IconName));
		}
		if (Icon3DName != null)
		{
			Fields.Add(new KeyValuePair<string, object>("icon_3d", Icon3DName));
			if (Layout != "sbs-lr")
			{
				Fields.Add(new KeyValuePair<string, object>("icon_3d_layout", Layout));
			}
		}

		StringBuilder Json = new StringBuilder("{\n");
		for (int Idx = 0; Idx < Fields.Count; Idx++)
		{
			object FieldValue = Fields[Idx].Value;
			Json.Append("  ").Append(JsonString(Fields[Idx].Key)).Append(": ");
			Json.Append(FieldValue is string Str ? JsonString(Str) : FieldValue.ToString());
			Json.Append(Idx + 1 < Fields.Count ? ",\n" : "\n");
		}
		return Json.Append("}\n").ToString();
	}

	// ^[a-z0-9][a-z0-9-]{0,31}$ (spec §3.4); empty when the name has no ASCII
	// letters or digits.
	private static string MakeAppId(string ProjectName)
	{
		StringBuilder Id = new StringBuilder();
		foreach (char C in ProjectName.ToLowerInvariant())
		{
			if ((C >= 'a' && C <= 'z') || (C >= '0' && C <= '9'))
			{
				Id.Append(C);
			}
			else if (Id.Length > 0 && Id[Id.Length - 1] != '-')
			{
				Id.Append('-');
			}
		}
		string Result = Id.ToString();
		if (Result.Length > 32)
		{
			Result = Result.Substring(0, 32);
		}
		return Result.TrimEnd('-');
	}

	private static string JsonString(string Value)
	{
		StringBuilder Out = new StringBuilder("\"");
		foreach (char C in Value)
		{
			switch (C)
			{
				case '"': Out.Append("\\\""); break;
				case '\\': Out.Append("\\\\"); break;
				case '\n': Out.Append("\\n"); break;
				case '\r': Out.Append("\\r"); break;
				case '\t': Out.Append("\\t"); break;
				default:
					if (C < 0x20)
					{
						Out.Append("\\u").Append(((int)C).ToString("x4"));
					}
					else
					{
						Out.Append(C);
					}
					break;
			}
		}
		return Out.Append('"').ToString();
	}

	// UE writes a string that needs it as "..." with FString::ReplaceCharWithEscapedChar
	// escapes; UBT strips the quotes but keeps the escapes.
	private static string UnescapeIniValue(string Value)
	{
		if (Value.IndexOf('\\') < 0)
		{
			return Value;
		}
		StringBuilder Out = new StringBuilder(Value.Length);
		for (int Idx = 0; Idx < Value.Length; Idx++)
		{
			char C = Value[Idx];
			if (C == '\\' && Idx + 1 < Value.Length)
			{
				char Next = Value[Idx + 1];
				string Replacement = Next switch
				{
					'\\' => "\\",
					'n' => "\n",
					'r' => "\r",
					't' => "\t",
					'\'' => "'",
					'"' => "\"",
					_ => null,
				};
				if (Replacement != null)
				{
					Out.Append(Replacement);
					Idx++;
					continue;
				}
			}
			Out.Append(C);
		}
		return Out.ToString();
	}

	// Rewriting identical content would only make UBT copy the file again.
	private static void WriteIfChanged(FileReference File, string Contents)
	{
		if (FileReference.Exists(File) && FileReference.ReadAllText(File) == Contents)
		{
			return;
		}
		DirectoryReference.CreateDirectory(File.Directory);
		FileReference.WriteAllText(File, Contents, new UTF8Encoding(false));
	}
}

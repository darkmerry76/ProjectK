// Copyright Epic Games, Inc. All Rights Reserved.

using System;
using System.IO;
using UnrealBuildTool;

public class KMGame : ModuleRules
{
	public KMGame(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"InputCore",
			"EMCore",
			"EMCoreGame",
			"EMTableCore",
			"EMDataTable",
			"UMG",
			"SlateCore",
			"Slate",
			"AIModule",
			"GameplayTasks",
			"ApplicationCore",
			"DeveloperSettings",
			"AnimGraphRuntime",
			"EnhancedInput",
			"GameplayTags",
			"EMCurveWarping",
			"MotionWarping",
			"Niagara",
			"EMMartialArts",
			"TemplateSequence",
			"MediaAssets",
			"GeometryCollectionEngine",
			"FieldSystemEngine",
			"Mover",
			"NavigationSystem"
		});

		if (Target.bBuildEditor == true)
		{
			PublicDependencyModuleNames.Add("UnrealEd");
		}
		
		if (Target.Platform == UnrealTargetPlatform.Android)
		{
			PublicDependencyModuleNames.Add("Launch");
		}
		
		PublicIncludePaths.Add("KMGame");
	}
}

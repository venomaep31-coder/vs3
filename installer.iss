[Setup]
AppName=VokalEQ
AppVersion=1.0.0
DefaultDirName={autopf}\VokalEQ
DisableProgramGroupPage=yes
OutputDir=output
OutputBaseFilename=VokalEQ-Setup
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
Compression=lzma2
SolidCompression=yes

[Files]
Source: "build\VokalEQ_artefacts\Release\VST3\VokalEQ.vst3\*"; DestDir: "{commoncf64}\VST3\VokalEQ.vst3"; Flags: recursesubdirs ignoreversion
Source: "build\VokalEQ_artefacts\Release\Standalone\VokalEQ.exe"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\VokalEQ"; Filename: "{app}\VokalEQ.exe"

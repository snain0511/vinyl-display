' Launch VinylHelper with no console window at all.
'
' WHY A VBS AND NOT JUST A MINIMISED SHORTCUT. VinylHelper is a console app,
' so Windows always creates a console for it. A shortcut set to "Minimised"
' still flashes that window on login and leaves it sitting in the taskbar for
' the rest of the session. WScript.Shell.Run with intWindowStyle = 0 creates
' the process with the window genuinely hidden, which is what "runs in the
' background" actually means here.
'
' The helper writes progress to stdout; hidden means that output is discarded.
' To see it again, run the exe directly from a terminal - the .lnk on the
' Desktop still does exactly that.
'
' bWaitOnReturn = False so this script exits immediately and does not hold up
' the rest of login.

Dim shell, fso, exePath, here
Set shell = CreateObject("WScript.Shell")
Set fso = CreateObject("Scripting.FileSystemObject")

' Resolve the exe relative to this script, so moving the project folder does
' not silently break startup the way an absolute path would.
here = fso.GetParentFolderName(WScript.ScriptFullName)
exePath = fso.BuildPath(here, "dist\VinylHelper.exe")

If Not fso.FileExists(exePath) Then
    ' Fail loudly rather than silently doing nothing: a missing exe at login is
    ' otherwise invisible until you notice the display never connects.
    MsgBox "Vinyl helper not found:" & vbCrLf & exePath, 48, "Vinyl Display"
    WScript.Quit 1
End If

shell.CurrentDirectory = fso.GetParentFolderName(exePath)
shell.Run """" & exePath & """", 0, False

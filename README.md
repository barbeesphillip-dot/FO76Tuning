# FO76 Tuning Recorder 1.0.0

A ReShade add-on that records Fallout 76 performance and settings into a report,
so the report can be reviewed for the best settings. It only reads data.

## Install
Copy `FO76Tuning.addon64` next to `Project76_GamePass.exe`
(`C:\XboxGames\Fallout 76\Content`), beside ReShade's `d3d11.dll` and the DLSS 5 add-ons.
No other files are touched; xScal keeps `dxgi.dll`.

## Use
1. Play somewhere demanding (a busy outdoor area, an event, your camp).
2. Press **F10**: you hear a beep and recording starts (30 s by default).
3. Keep playing normally. A second beep means the report is saved.
4. The report is in `FO76Tuning\report_NN_<label>.txt` in the game folder.

In the ReShade menu (Home) > Add-ons > FO76 Tuning Recorder you can set a label
(for example `dlss5-on`) and the length. For comparisons, record the same spot
once with a setting on and once with it off, using different labels.

Your Windows user name is replaced with `<user>` in the report.

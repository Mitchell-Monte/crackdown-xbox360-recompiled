# The settings window shared by the Crackdown and Crackdown 2 co-op editions (the same file in both). It only shows
# choices and reports them; the scripts that use it decide what each setting means and where it is saved.
#   Rows : New-MenuRow key label hint values names current   (an unknown current value shows -Default, or the first)
#   Menu : Show-CoopMenu -Title .. -Accent .. -Pages @(@{ Name = 'Game'; Rows = @(..) }, ..) -Save { } -Running { } -Start { }
# Mouse: the arrows, or click a value to go to the next one. Keyboard: Tab / Up / Down pick a row, Left / Right change it,
# Ctrl+Tab changes page, Enter saves and starts, Esc closes. Controller (any of the four, while the window is in front):
# D-pad or left stick like the arrow keys, A next value, LB / RB page, X save, Start saves and starts, B closes.
Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase
if (-not ('MenuPad' -as [type])) {
  Add-Type @'
using System; using System.Runtime.InteropServices;
public static class MenuPad {
  [StructLayout(LayoutKind.Sequential)] struct State { public uint Packet; public ushort Buttons; public byte LT, RT; public short LX, LY, RX, RY; }
  [DllImport("xinput1_4.dll")] static extern int XInputGetState(int pad, out State s);
  static readonly int[] skip = new int[4];
  // The buttons held on any controller; the left stick counts as the D-pad. An empty slot is asked again only now and
  // then, because asking for a missing controller is slow.
  public static int Buttons() {
    int all = 0;
    for (int i = 0; i < 4; i++) {
      if (skip[i] > 0) { skip[i]--; continue; }
      State s;
      try { if (XInputGetState(i, out s) != 0) { skip[i] = 60; continue; } } catch (DllNotFoundException) { return 0; }
      all |= s.Buttons;
      if (Math.Abs((int)s.LY) >= Math.Abs((int)s.LX)) { if (s.LY > 16000) all |= 1; else if (s.LY < -16000) all |= 2; }
      else if (s.LX < -16000) all |= 4; else if (s.LX > 16000) all |= 8;
    }
    return all;
  }
}
'@
}

function New-MenuRow([string]$Key, [string]$Label, [string]$Hint, [string[]]$Values, [string[]]$Names, [string]$Current, [string]$Default = '') {
  $index = [array]::IndexOf($Values, $Current)
  if ($index -lt 0) { $index = [Math]::Max(0, [array]::IndexOf($Values, $Default)) }
  [pscustomobject]@{ Key = $Key; Label = $Label; Hint = $Hint; Values = $Values; Names = $Names; Index = $index; Enabled = $true; Ui = $null }
}
function Get-MenuValue($row) { $row.Values[$row.Index] }

$script:MenuXaml = @'
<Window xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
    Width="860" Height="700" WindowStyle="None" AllowsTransparency="True" Background="Transparent" ResizeMode="CanMinimize"
    WindowStartupLocation="CenterScreen" FontFamily="Segoe UI" FontSize="14" Foreground="#EEF1F4" UseLayoutRounding="True">
  <Window.Resources>
    <SolidColorBrush x:Key="Accent" Color="ACCENT"/>
    <Style x:Key="Flat" TargetType="Button">
      <Setter Property="Foreground" Value="#EEF1F4"/><Setter Property="Background" Value="#262C34"/>
      <Setter Property="BorderBrush" Value="#39414C"/><Setter Property="Cursor" Value="Hand"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/>
      <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="Button">
        <Border x:Name="b" Background="{TemplateBinding Background}" BorderBrush="{TemplateBinding BorderBrush}" BorderThickness="1" CornerRadius="5">
          <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center" Margin="{TemplateBinding Padding}"/></Border>
        <ControlTemplate.Triggers>
          <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="b" Property="BorderBrush" Value="{StaticResource Accent}"/></Trigger>
          <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="b" Property="BorderBrush" Value="{StaticResource Accent}"/></Trigger>
          <Trigger Property="IsPressed" Value="True"><Setter TargetName="b" Property="Opacity" Value="0.75"/></Trigger>
        </ControlTemplate.Triggers></ControlTemplate></Setter.Value></Setter>
    </Style>
    <Style x:Key="Bare" TargetType="Button" BasedOn="{StaticResource Flat}">
      <Setter Property="Background" Value="Transparent"/><Setter Property="BorderBrush" Value="Transparent"/><Setter Property="Foreground" Value="#A9B2BD"/>
    </Style>
    <Style x:Key="Primary" TargetType="Button" BasedOn="{StaticResource Flat}">
      <Setter Property="Background" Value="{StaticResource Accent}"/><Setter Property="BorderBrush" Value="{StaticResource Accent}"/>
      <Setter Property="Foreground" Value="#0E1114"/><Setter Property="FontWeight" Value="Bold"/>
    </Style>
    <Style TargetType="ScrollBar"><Setter Property="Width" Value="6"/><Setter Property="Template"><Setter.Value>
      <ControlTemplate TargetType="ScrollBar"><Track x:Name="PART_Track" IsDirectionReversed="True"><Track.Thumb><Thumb><Thumb.Template>
        <ControlTemplate TargetType="Thumb"><Border Background="#4A5461" CornerRadius="3"/></ControlTemplate></Thumb.Template></Thumb></Track.Thumb></Track></ControlTemplate>
    </Setter.Value></Setter></Style>
  </Window.Resources>
  <Border CornerRadius="10" Background="#14181D" BorderBrush="#333B45" BorderThickness="1">
    <Grid>
      <Grid.ColumnDefinitions><ColumnDefinition Width="190"/><ColumnDefinition/></Grid.ColumnDefinitions>
      <Border CornerRadius="10,0,0,10" Background="#0E1115" BorderBrush="#262D36" BorderThickness="0,0,1,0">
        <DockPanel Margin="16,24,16,16" LastChildFill="False">
          <StackPanel x:Name="Brand" DockPanel.Dock="Top" Margin="6,0,0,28">
            <Border Background="{StaticResource Accent}" Height="4" Width="36" HorizontalAlignment="Left" Margin="0,0,0,12"/>
            <TextBlock x:Name="Title" FontFamily="Bahnschrift, Segoe UI" FontSize="21" FontWeight="Bold"/>
            <TextBlock Text="CO-OP SETTINGS" Foreground="{StaticResource Accent}" FontSize="11" FontWeight="SemiBold" Margin="0,4,0,0"/>
          </StackPanel>
          <StackPanel x:Name="Tabs" DockPanel.Dock="Top"/>
          <StackPanel DockPanel.Dock="Bottom" Margin="6,0,0,0" TextElement.Foreground="#7D8793" TextElement.FontSize="11.5">
            <TextBlock Text="CONTROLLER" FontSize="10" FontWeight="SemiBold" Foreground="{StaticResource Accent}" Margin="0,0,0,3"/>
            <DockPanel><TextBlock Text="LB / RB" Width="58" Foreground="#A9B2BD"/><TextBlock Text="page"/></DockPanel>
            <DockPanel><TextBlock Text="D-pad" Width="58" Foreground="#A9B2BD"/><TextBlock Text="move, change"/></DockPanel>
            <DockPanel><TextBlock Text="X" Width="58" Foreground="#A9B2BD"/><TextBlock Text="save"/></DockPanel>
            <DockPanel><TextBlock Text="Start" Width="58" Foreground="#A9B2BD"/><TextBlock Text="save and start"/></DockPanel>
            <DockPanel><TextBlock Text="B" Width="58" Foreground="#A9B2BD"/><TextBlock Text="close"/></DockPanel>
          </StackPanel>
          <TextBlock x:Name="Foot" DockPanel.Dock="Bottom" Foreground="#7D8793" FontSize="11.5" TextWrapping="Wrap" Margin="6,0,0,14"/>
        </DockPanel>
      </Border>
      <Grid Grid.Column="1">
        <Grid.RowDefinitions><RowDefinition Height="66"/><RowDefinition/><RowDefinition Height="78"/></Grid.RowDefinitions>
        <Grid x:Name="Bar" Background="Transparent">
          <TextBlock x:Name="PageName" FontFamily="Bahnschrift, Segoe UI" FontSize="22" FontWeight="SemiBold" VerticalAlignment="Center" Margin="24,6,0,0"/>
          <StackPanel Orientation="Horizontal" HorizontalAlignment="Right" VerticalAlignment="Center" Margin="0,0,14,0">
            <Button x:Name="Min" Style="{StaticResource Bare}" Width="34" Height="30" Content="&#x2013;" IsTabStop="False" ToolTip="Minimize"/>
            <Button x:Name="Close" Style="{StaticResource Bare}" Width="34" Height="30" Content="&#x2715;" IsTabStop="False" ToolTip="Close without saving"/>
          </StackPanel>
        </Grid>
        <ScrollViewer x:Name="Scroll" Grid.Row="1" VerticalScrollBarVisibility="Auto" Margin="24,0,10,0" Focusable="False">
          <StackPanel x:Name="Rows" Margin="0,0,14,0"/>
        </ScrollViewer>
        <Border Grid.Row="2" BorderBrush="#262D36" BorderThickness="0,1,0,0" Padding="24,0">
          <Grid><TextBlock x:Name="Status" VerticalAlignment="Center" Foreground="#A9B2BD" FontSize="12.5" TextWrapping="Wrap" Margin="0,0,330,0"/>
            <StackPanel Orientation="Horizontal" HorizontalAlignment="Right" VerticalAlignment="Center">
              <Button x:Name="SaveB" Style="{StaticResource Flat}" Width="104" Height="42" Content="Save" Margin="0,0,10,0"/>
              <Button x:Name="StartB" Style="{StaticResource Primary}" Width="196" Height="42" Content="SAVE AND START"/>
            </StackPanel></Grid>
        </Border>
      </Grid>
    </Grid>
  </Border>
</Window>
'@
# One setting: name and hint on the left; arrows, the value and a line showing how far along the choices it is on the right.
$script:RowXaml = @'
<Border xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
    Background="#1B2027" BorderBrush="#1B2027" BorderThickness="1" CornerRadius="6" Padding="14,0,10,0" Height="54" Margin="0,0,0,6" Focusable="True" FocusVisualStyle="{x:Null}">
  <Grid><Grid.ColumnDefinitions><ColumnDefinition/><ColumnDefinition Width="246"/></Grid.ColumnDefinitions>
    <StackPanel VerticalAlignment="Center"><TextBlock x:Name="Label" FontWeight="SemiBold"/>
      <TextBlock x:Name="Hint" Foreground="#98A2AE" FontSize="11.5" Margin="0,1,0,0" TextTrimming="CharacterEllipsis"/></StackPanel>
    <Grid Grid.Column="1" VerticalAlignment="Center" Height="36"><Grid.ColumnDefinitions><ColumnDefinition Width="34"/><ColumnDefinition/><ColumnDefinition Width="34"/></Grid.ColumnDefinitions>
      <Button x:Name="Prev" Content="&#x25C0;" FontSize="11" IsTabStop="False"/>
      <Button x:Name="Value" Grid.Column="1" Margin="4,0" IsTabStop="False"/>
      <Button x:Name="Next" Grid.Column="2" Content="&#x25B6;" FontSize="11" IsTabStop="False"/>
      <Border Grid.Column="1" x:Name="Fill" Height="2" VerticalAlignment="Bottom" HorizontalAlignment="Left" Margin="10,0,0,3" Width="0" CornerRadius="1"/>
    </Grid></Grid>
</Border>
'@

function Update-MenuRow($row) {
  $ui = $row.Ui; if (-not $ui) { return }
  $last = $row.Values.Count - 1
  $ui.Value.Content = $row.Names[$row.Index]
  $ui.Prev.IsEnabled = $row.Index -gt 0; $ui.Next.IsEnabled = $row.Index -lt $last
  $ui.Prev.Opacity = if ($row.Index -gt 0) { 1 } else { 0.3 }; $ui.Next.Opacity = if ($row.Index -lt $last) { 1 } else { 0.3 }
  # The line only makes sense for amounts, not for on/off and named choices.
  $ui.Fill.Width = if ($last -ge 3 -and -not ($row.Values -match '[^0-9-]')) { 6 + 144 * $row.Index / $last } else { 0 }
  $ui.Card.IsEnabled = $row.Enabled; $ui.Card.Opacity = if ($row.Enabled) { 1 } else { 0.4 }
}
function Step-MenuRow($row, [int]$by, [switch]$Wrap) {
  if (-not $row.Enabled) { return }
  $n = $row.Values.Count; $to = $row.Index + $by
  if ($Wrap) { $to = ($to + $n) % $n }
  if ($to -lt 0 -or $to -ge $n -or $to -eq $row.Index) { return }
  $row.Index = $to; $script:menu.Unsaved = $true; $script:menu.CloseAsked = $false; $script:menu.StartAsked = $false
  if ($script:menu.Changed) { & $script:menu.Changed }
  foreach ($p in $script:menu.Pages) { foreach ($r in $p.Rows) { Update-MenuRow $r } }
  Set-MenuStatus 'Not saved yet.'
}
function Set-MenuStatus([string]$text, [string]$color = '#A9B2BD') {
  $script:menu.Ui.Status.Text = $text; $script:menu.Ui.Status.Foreground = $color
}
function Select-MenuPage([int]$index) {
  $m = $script:menu; $m.Page = $index; $m.Row = -1
  $m.Ui.PageName.Text = $m.Pages[$index].Name; $m.Ui.Rows.Children.Clear()
  foreach ($r in $m.Pages[$index].Rows) { [void]$m.Ui.Rows.Children.Add($r.Ui.Card) }
  $m.Ui.Scroll.ScrollToTop()
  for ($i = 0; $i -lt $m.TabButtons.Count; $i++) {
    $on = $i -eq $index; $b = $m.TabButtons[$i]
    $b.Background = if ($on) { '#20262E' } else { 'Transparent' }
    $b.Foreground = if ($on) { $m.Accent } else { '#C3CAD3' }
    $b.FontWeight = if ($on) { 'Bold' } else { 'Normal' }
  }
}

# Marks a row of the page as the current one; $by looks for the next row that can be used in that direction.
function Select-MenuRow([int]$index, [int]$by = 0) {
  $m = $script:menu; $list = $m.Pages[$m.Page].Rows
  while ($index -ge 0 -and $index -lt $list.Count -and -not $list[$index].Enabled) { if ($by -eq 0) { $by = 1 }; $index += $by }
  if ($index -lt 0 -or $index -ge $list.Count) { return }
  foreach ($r in $list) { $r.Ui.Card.BorderBrush = '#1B2027' }
  $m.Row = $index; $card = $list[$index].Ui.Card
  [void]$card.Focus(); $card.BringIntoView(); $card.BorderBrush = $m.Accent
}
function Push-MenuButton($button) { $button.RaiseEvent((New-Object Windows.RoutedEventArgs ([Windows.Controls.Primitives.ButtonBase]::ClickEvent))) }
# One look at the controller: $now is the held buttons, $ms a running clock. A held direction repeats.
function Step-MenuPad([int]$now, [long]$ms) {
  $m = $script:menu; $new = $now -band -bnot $m.PadHeld; $m.PadHeld = $now
  $way = $now -band 15
  if ($new -band 15) { $m.PadNext = $ms + 400 }
  elseif ($way -and $ms -ge $m.PadNext) { $new = $new -bor $way; $m.PadNext = $ms + 110 }
  if (-not $new) { return }
  # Not named $rows: the callbacks run inside this call and would see it instead of their own $rows.
  $menuRows = $m.Pages[$m.Page].Rows
  if ($m.Row -lt 0) { if ($new -band 0x100F) { Select-MenuRow 0; return } }
  elseif ($new -band 1) { Select-MenuRow ($m.Row - 1) -1 }
  elseif ($new -band 2) { Select-MenuRow ($m.Row + 1) 1 }
  elseif ($new -band 4) { Step-MenuRow $menuRows[$m.Row] -1 }
  elseif ($new -band 8) { Step-MenuRow $menuRows[$m.Row] 1 }
  elseif ($new -band 0x1000) { Step-MenuRow $menuRows[$m.Row] 1 -Wrap }
  $n = $m.Pages.Count
  if ($new -band 0x100) { Select-MenuPage (($m.Page + $n - 1) % $n); Select-MenuRow 0 }
  elseif ($new -band 0x200) { Select-MenuPage (($m.Page + 1) % $n); Select-MenuRow 0 }
  elseif ($new -band 0x4000) { Push-MenuButton $m.Ui.SaveB }
  elseif ($new -band 0x10) { Push-MenuButton $m.Ui.StartB }
  elseif ($new -band 0x2000) {
    if ($m.Unsaved -and -not $m.CloseAsked) { Set-MenuStatus 'Not saved. Press B again to close anyway.' '#FF8A7A'; $m.CloseAsked = $true }
    else { $m.Ui.Window.Close() }
  }
}

# Builds the window and returns it, ready for ShowDialog.
function New-CoopMenu([string]$Title, [string]$Accent, [object[]]$Pages, [scriptblock]$Save, [scriptblock]$Running, [scriptblock]$Start,
                      [scriptblock]$Changed, [string]$Foot = '', [string]$Status = '', [switch]$Warn) {
  $window = [Windows.Markup.XamlReader]::Parse($script:MenuXaml.Replace('ACCENT', $Accent))
  $ui = @{ Window = $window }
  foreach ($n in 'Title', 'Tabs', 'Foot', 'Bar', 'PageName', 'Min', 'Close', 'Scroll', 'Rows', 'Status', 'SaveB', 'StartB', 'Brand') { $ui[$n] = $window.FindName($n) }
  $script:menu = @{ Ui = $ui; Pages = $Pages; Accent = $Accent; Page = 0; Row = -1; TabButtons = @(); Title = $Title
    PadHeld = 0xFFFF; PadNext = 0; Unsaved = $false; CloseAsked = $false; StartAsked = $false
    Save = $Save; Running = $Running; Start = $Start; Changed = $Changed }
  $window.Title = "$Title Co-op Settings"; $ui.Title.Text = $Title.ToUpper(); $ui.Foot.Text = $Foot
  $window.Height = [Math]::Min(700, [Windows.SystemParameters]::WorkArea.Height - 10)

  for ($i = 0; $i -lt $Pages.Count; $i++) {
    $b = New-Object Windows.Controls.Button
    $b.Style = $window.FindResource('Bare'); $b.Content = $Pages[$i].Name; $b.Height = 42; $b.FontSize = 15; $b.Margin = '0,0,0,4'; $b.Tag = $i
    $b.Add_Click({ Select-MenuPage $this.Tag })
    [void]$ui.Tabs.Children.Add($b); $script:menu.TabButtons += $b
    foreach ($row in $Pages[$i].Rows) {
      $card = [Windows.Markup.XamlReader]::Parse($script:RowXaml)
      $row.Ui = @{ Card = $card }
      foreach ($n in 'Label', 'Hint', 'Prev', 'Value', 'Next', 'Fill') { $row.Ui[$n] = $card.FindName($n) }
      $row.Ui.Label.Text = $row.Label; $row.Ui.Hint.Text = $row.Hint; $row.Ui.Hint.ToolTip = $row.Hint
      $row.Ui.Fill.Background = $Accent; $card.Tag = $row
      foreach ($n in 'Prev', 'Value', 'Next') { $row.Ui[$n].Style = $window.FindResource('Flat'); $row.Ui[$n].Tag = $row }
      $row.Ui.Prev.Add_Click({ Step-MenuRow $this.Tag -1 }); $row.Ui.Next.Add_Click({ Step-MenuRow $this.Tag 1 })
      $row.Ui.Value.Add_Click({ Step-MenuRow $this.Tag 1 -Wrap })
      $card.Add_MouseEnter({ $this.BorderBrush = '#3A434E' }); $card.Add_MouseLeave({ $this.BorderBrush = if ($this.IsKeyboardFocused) { $script:menu.Accent } else { '#1B2027' } })
      $card.Add_GotKeyboardFocus({ $this.BorderBrush = $script:menu.Accent; $script:menu.Row = [array]::IndexOf(@($script:menu.Pages[$script:menu.Page].Rows), $this.Tag) }); $card.Add_LostKeyboardFocus({ $this.BorderBrush = '#1B2027' })
      $card.Add_KeyDown({
        $k = "$($_.Key)"
        if ($k -eq 'Left') { Step-MenuRow $this.Tag -1; $_.Handled = $true } elseif ($k -eq 'Right') { Step-MenuRow $this.Tag 1; $_.Handled = $true }
        elseif ($k -eq 'Up' -or $k -eq 'Down') {
          $way = if ($k -eq 'Up') { 'Previous' } else { 'Next' }
          [void]$this.MoveFocus((New-Object Windows.Input.TraversalRequest ([Windows.Input.FocusNavigationDirection]$way))); $_.Handled = $true }
      })
    }
  }
  $ui.Bar.Add_MouseLeftButtonDown({ $script:menu.Ui.Window.DragMove() }); $ui.Brand.Add_MouseLeftButtonDown({ $script:menu.Ui.Window.DragMove() })
  $ui.Min.Add_Click({ $script:menu.Ui.Window.WindowState = 'Minimized' }); $ui.Close.Add_Click({ $script:menu.Ui.Window.Close() })
  $ui.SaveB.Add_Click({
    & $script:menu.Save; $script:menu.Unsaved = $false
    Set-MenuStatus $(if (& $script:menu.Running) { 'Saved. Restart the games to use it.' } else { 'Saved.' }) '#6FD08C'
  })
  $ui.StartB.Add_Click({
    # Asked in the window itself, so a controller can answer it.
    if (-not $script:menu.StartAsked -and (& $script:menu.Running)) {
      Set-MenuStatus 'The game is already running. Press again to close it and start with these settings.' '#FF8A7A'
      $script:menu.StartAsked = $true; return
    }
    & $script:menu.Save; & $script:menu.Start; $script:menu.Ui.Window.Close()
  })
  $window.Add_PreviewKeyDown({
    if ("$($_.Key)" -eq 'Tab' -and ([Windows.Input.Keyboard]::Modifiers -band [Windows.Input.ModifierKeys]::Control)) {
      Select-MenuPage (($script:menu.Page + 1) % $script:menu.Pages.Count); $_.Handled = $true }
  })
  $window.Add_KeyDown({
    if ("$($_.Key)" -eq 'Escape') { $script:menu.Ui.Window.Close() }
    elseif ("$($_.Key)" -eq 'Return') { Push-MenuButton $script:menu.Ui.StartB }
  })
  # Buttons already held when the window opens or comes back to the front do nothing until they are let go.
  $script:menu.Clock = [Diagnostics.Stopwatch]::StartNew()
  $timer = New-Object Windows.Threading.DispatcherTimer; $timer.Interval = [TimeSpan]::FromMilliseconds(33)
  $timer.Add_Tick({
    if ($script:menu.Ui.Window.IsActive) { Step-MenuPad ([MenuPad]::Buttons()) $script:menu.Clock.ElapsedMilliseconds } else { $script:menu.PadHeld = 0xFFFF }
  })
  $script:menu.Timer = $timer; $window.Add_Closed({ $script:menu.Timer.Stop() }); $timer.Start()
  if ($Changed) { & $Changed }
  foreach ($p in $Pages) { foreach ($r in $p.Rows) { Update-MenuRow $r } }
  Set-MenuStatus $Status $(if ($Warn) { '#FF8A7A' } else { '#A9B2BD' })
  Select-MenuPage 0
  $window
}

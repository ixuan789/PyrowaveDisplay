using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices.WindowsRuntime;
using Microsoft.UI;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using PyrowaveDisplay.Native;
using Win32Interop = PyrowaveDisplay.Native.Win32Interop;
using Windows.UI;

namespace PyrowaveDisplay.Views;

/// <summary>
/// Centralized Fluent Design 2 tokens, WinUI 3 Styles, and typed card/dialog builders.
/// Every custom Style inherits (BasedOn) from the standard WinUI 3 default Style.
/// </summary>
internal static class AppTheme
{
    public const double ControlWidth = 220;
    public const double CardMinHeight = 64;
    public const double CardCornerRadius = 4;
    public const double CardGap = 4;
    public const double IconGap = 16;

    public const string KeyPageTitle = "PyroPageTitleStyle";
    public const string KeySectionHeader = "PyroSectionHeaderStyle";
    public const string KeyCardTitle = "PyroCardTitleStyle";
    public const string KeyCardDesc = "PyroCardDescStyle";
    public const string KeySettingsCombo = "PyroSettingsComboStyle";
    public const string KeySettingsExpander = "PyroSettingsExpanderStyle";
    public const string KeySettingsToggle = "PyroSettingsToggleStyle";

    public static readonly Color AccentBlue = Color.FromArgb(255, 0, 120, 212);
    public static readonly Color SuccessGreen = Color.FromArgb(255, 16, 137, 62);
    public static readonly Color WarningAmber = Color.FromArgb(255, 193, 120, 0);
    public static readonly Color DangerRed = Color.FromArgb(255, 196, 43, 28);

    private static Style? FindStyle(ResourceDictionary resources, string key)
    {
        if (resources.TryGetValue(key, out var val) && val is Style s) return s;
        foreach (var dict in resources.MergedDictionaries)
        {
            if (dict.TryGetValue(key, out var mval) && mval is Style ms) return ms;
        }
        return null;
    }

    private static Style? DeriveStyle(ResourceDictionary resources, Type targetType, string baseKey)
    {
        var baseStyle = FindStyle(resources, baseKey);
        if (baseStyle is null) return null;
        return new Style(targetType) { BasedOn = baseStyle };
    }

    public static void Register(ResourceDictionary resources)
    {
        var pageTitle = DeriveStyle(resources, typeof(TextBlock), "TitleTextBlockStyle");
        if (pageTitle is not null)
        {
            pageTitle.Setters.Add(new Setter(FrameworkElement.MarginProperty, new Thickness(0, 0, 0, 18)));
            resources[KeyPageTitle] = pageTitle;
        }

        var sectionHeader = DeriveStyle(resources, typeof(TextBlock), "BodyStrongTextBlockStyle");
        if (sectionHeader is not null)
        {
            sectionHeader.Setters.Add(new Setter(FrameworkElement.MarginProperty, new Thickness(0, 20, 0, 8)));
            resources[KeySectionHeader] = sectionHeader;
        }

        var cardTitle = DeriveStyle(resources, typeof(TextBlock), "BodyTextBlockStyle");
        if (cardTitle is not null) resources[KeyCardTitle] = cardTitle;

        var cardDesc = DeriveStyle(resources, typeof(TextBlock), "CaptionTextBlockStyle");
        if (cardDesc is not null)
        {
            cardDesc.Setters.Add(new Setter(UIElement.OpacityProperty, 0.65));
            cardDesc.Setters.Add(new Setter(TextBlock.TextWrappingProperty, TextWrapping.Wrap));
            resources[KeyCardDesc] = cardDesc;
        }

        // Fix WinUI 3 MicaBackdrop transparent ComboBox popup:
        // Default ComboBoxDropDownBackground maps to AcrylicInAppFillColorDefaultBrush which samples
        // the transparent XAML root behind Mica. Override with solid Fluent 2 flyout surface brushes.
        static void SetComboDropDownTheme(ResourceDictionary resources, string themeKey, Color bg, Color border)
        {
            if (!resources.ThemeDictionaries.TryGetValue(themeKey, out var obj) || obj is not ResourceDictionary dict)
            {
                dict = new ResourceDictionary();
                resources.ThemeDictionaries[themeKey] = dict;
            }
            dict["ComboBoxDropDownBackground"] = new SolidColorBrush(bg);
            dict["ComboBoxDropDownBorderBrush"] = new SolidColorBrush(border);
        }
        SetComboDropDownTheme(resources, "Dark", Color.FromArgb(255, 44, 44, 44), Color.FromArgb(255, 68, 68, 68));
        SetComboDropDownTheme(resources, "Default", Color.FromArgb(255, 44, 44, 44), Color.FromArgb(255, 68, 68, 68));
        SetComboDropDownTheme(resources, "Light", Color.FromArgb(255, 249, 249, 249), Color.FromArgb(255, 224, 224, 224));

        var combo = DeriveStyle(resources, typeof(ComboBox), "DefaultComboBoxStyle");
        if (combo is not null)
        {
            combo.Setters.Add(new Setter(FrameworkElement.WidthProperty, ControlWidth));
            combo.Setters.Add(new Setter(FrameworkElement.VerticalAlignmentProperty, VerticalAlignment.Center));
            resources[KeySettingsCombo] = combo;
        }

        var toggle = DeriveStyle(resources, typeof(ToggleSwitch), "DefaultToggleSwitchStyle");
        if (toggle is not null)
        {
            toggle.Setters.Add(new Setter(FrameworkElement.MinWidthProperty, 0.0));
            toggle.Setters.Add(new Setter(FrameworkElement.HorizontalAlignmentProperty, HorizontalAlignment.Right));
            toggle.Setters.Add(new Setter(FrameworkElement.VerticalAlignmentProperty, VerticalAlignment.Center));
            toggle.Setters.Add(new Setter(Control.PaddingProperty, new Thickness(0)));
            resources[KeySettingsToggle] = toggle;
        }

        var expander = DeriveStyle(resources, typeof(Expander), "DefaultExpanderStyle");
        if (expander is not null)
        {
            expander.Setters.Add(new Setter(FrameworkElement.MinHeightProperty, CardMinHeight));
            expander.Setters.Add(new Setter(FrameworkElement.HorizontalAlignmentProperty, HorizontalAlignment.Stretch));
            expander.Setters.Add(new Setter(Control.HorizontalContentAlignmentProperty, HorizontalAlignment.Stretch));
            expander.Setters.Add(new Setter(FrameworkElement.MarginProperty, new Thickness(0, 0, 0, CardGap)));
            resources[KeySettingsExpander] = expander;
        }
    }

    public static Style? GetStyle(string key) =>
        Application.Current.Resources.TryGetValue(key, out var obj) && obj is Style s ? s : null;

    public static void ApplyCardSurface(Border border)
    {
        if (Application.Current.Resources.TryGetValue("CardBackgroundFillColorDefaultBrush", out var bg) && bg is Brush bgBrush)
            border.Background = bgBrush;
        if (Application.Current.Resources.TryGetValue("CardStrokeColorDefaultBrush", out var stroke) && stroke is Brush strokeBrush)
            border.BorderBrush = strokeBrush;
    }

    public static void ApplyAccentButton(Button btn)
    {
        if (Application.Current.Resources.TryGetValue("AccentButtonStyle", out var obj) && obj is Style s)
            btn.Style = s;
    }

    private static bool s_uacShieldChecked;
    private static int s_uacShieldW;
    private static int s_uacShieldH;
    private static byte[]? s_uacShieldBgra;

    public static UIElement CreateUacShieldIcon(double size = 15)
    {
        if (!s_uacShieldChecked)
        {
            s_uacShieldChecked = true;
            if (Win32Interop.TryLoadUacShieldBgra(out int w, out int h, out var bgra))
            {
                s_uacShieldW = w;
                s_uacShieldH = h;
                s_uacShieldBgra = bgra;
            }
        }

        if (s_uacShieldBgra is not null && s_uacShieldW > 0 && s_uacShieldH > 0)
        {
            try
            {
                var wb = new WriteableBitmap(s_uacShieldW, s_uacShieldH);
                using (var stream = wb.PixelBuffer.AsStream())
                {
                    stream.Write(s_uacShieldBgra, 0, s_uacShieldBgra.Length);
                }
                return new Image
                {
                    Source = wb,
                    Width = size,
                    Height = size,
                    Stretch = Stretch.Uniform,
                    VerticalAlignment = VerticalAlignment.Center
                };
            }
            catch { }
        }

        return new FontIcon
        {
            FontFamily = new FontFamily("Segoe Fluent Icons"),
            Glyph = "\uEA18",
            FontSize = size,
            VerticalAlignment = VerticalAlignment.Center
        };
    }

    public static Button CreateUacButton(string text, bool accent = false)
    {
        var btn = new Button
        {
            Padding = new Thickness(12, 5, 14, 6),
            VerticalAlignment = VerticalAlignment.Center
        };
        SetUacButtonContent(btn, text, isBusy: false);
        if (accent) ApplyAccentButton(btn);
        return btn;
    }

    public static void SetUacButtonContent(Button btn, string text, bool isBusy)
    {
        var row = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = 6,
            VerticalAlignment = VerticalAlignment.Center
        };
        if (isBusy)
        {
            row.Children.Add(new ProgressRing
            {
                IsActive = true,
                Width = 14,
                Height = 14,
                VerticalAlignment = VerticalAlignment.Center
            });
        }
        else
        {
            row.Children.Add(CreateUacShieldIcon(15));
        }
        row.Children.Add(new TextBlock
        {
            Text = text,
            VerticalAlignment = VerticalAlignment.Center
        });
        btn.Content = row;
    }

    private static readonly SolidColorBrush s_comboDarkBg = new(Color.FromArgb(255, 44, 44, 44));
    private static readonly SolidColorBrush s_comboDarkBorder = new(Color.FromArgb(255, 72, 72, 72));
    private static readonly SolidColorBrush s_comboLightBg = new(Color.FromArgb(255, 249, 249, 249));
    private static readonly SolidColorBrush s_comboLightBorder = new(Color.FromArgb(255, 218, 218, 218));

    private static Border? FindPopupBorder(DependencyObject? root)
    {
        if (root is null) return null;
        if (root is Border b && b.Name == "PopupBorder") return b;
        int count = VisualTreeHelper.GetChildrenCount(root);
        for (int i = 0; i < count; i++)
        {
            var found = FindPopupBorder(VisualTreeHelper.GetChild(root, i));
            if (found is not null) return found;
        }
        return null;
    }

    private static void ApplyOpaqueComboPopup(ComboBox cb)
    {
        try
        {
            if (cb.XamlRoot is null) return;
            bool isLight = cb.ActualTheme == ElementTheme.Light;
            var bg = isLight ? s_comboLightBg : s_comboDarkBg;
            var border = isLight ? s_comboLightBorder : s_comboDarkBorder;
            foreach (var popup in VisualTreeHelper.GetOpenPopupsForXamlRoot(cb.XamlRoot))
            {
                var pb = FindPopupBorder(popup.Child);
                if (pb is not null)
                {
                    popup.SystemBackdrop = null;
                    pb.Background = bg;
                    pb.BorderBrush = border;
                }
            }
        }
        catch { }
    }

    public static ComboBox CreateComboBox(params string[] items)
    {
        var cb = new ComboBox { Width = ControlWidth, VerticalAlignment = VerticalAlignment.Center };
        if (GetStyle(KeySettingsCombo) is Style s) cb.Style = s;
        cb.DropDownOpened += (_, _) =>
        {
            ApplyOpaqueComboPopup(cb);
            cb.DispatcherQueue?.TryEnqueue(() => ApplyOpaqueComboPopup(cb));
        };
        foreach (var item in items) cb.Items.Add(item);
        if (items.Length > 0) cb.SelectedIndex = 0;
        return cb;
    }

    public static ToggleSwitch CreateToggle(bool isOn = false, bool isEnabled = true)
    {
        var ts = new ToggleSwitch
        {
            MinWidth = 0,
            HorizontalAlignment = HorizontalAlignment.Right,
            VerticalAlignment = VerticalAlignment.Center,
            Padding = new Thickness(0),
            OnContent = "开",
            OffContent = "关",
            IsOn = isOn,
            IsEnabled = isEnabled
        };
        if (GetStyle(KeySettingsToggle) is Style s) ts.Style = s;
        return ts;
    }

    public static TextBlock CreatePageTitle(string text) => new()
    {
        Text = text,
        Style = GetStyle(KeyPageTitle)
    };

    public static TextBlock CreateSectionHeader(string text) => new()
    {
        Text = text,
        Style = GetStyle(KeySectionHeader)
    };

    public static Border CreateSettingsCard(
        Symbol icon,
        string header,
        string description,
        FrameworkElement actionControl) =>
        CreateSettingsCard(icon, header, description, actionControl, out _, out _);

    public static Border CreateSettingsCard(
        Symbol icon,
        string header,
        string description,
        FrameworkElement actionControl,
        out TextBlock descriptionBlock) =>
        CreateSettingsCard(icon, header, description, actionControl, out _, out descriptionBlock);

    public static Border CreateSettingsCard(
        Symbol icon,
        string header,
        string description,
        FrameworkElement actionControl,
        out StackPanel textStack,
        out TextBlock descriptionBlock)
    {
        var grid = new Grid
        {
            ColumnSpacing = IconGap,
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = GridLength.Auto },
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };

        var ic = new SymbolIcon(icon) { VerticalAlignment = VerticalAlignment.Center };
        Grid.SetColumn(ic, 0);
        grid.Children.Add(ic);

        var titleTb = new TextBlock { Text = header, Style = GetStyle(KeyCardTitle) };
        descriptionBlock = new TextBlock { Text = description, Style = GetStyle(KeyCardDesc) };
        textStack = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Spacing = 2 };
        textStack.Children.Add(titleTb);
        textStack.Children.Add(descriptionBlock);
        Grid.SetColumn(textStack, 1);
        grid.Children.Add(textStack);

        actionControl.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(actionControl, 2);
        grid.Children.Add(actionControl);

        var border = new Border
        {
            MinHeight = CardMinHeight,
            HorizontalAlignment = HorizontalAlignment.Stretch,
            CornerRadius = new CornerRadius(CardCornerRadius),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(16, 12, 16, 12),
            Margin = new Thickness(0, 0, 0, CardGap),
            Child = grid
        };
        ApplyCardSurface(border);
        return border;
    }

    public static Expander CreateSettingsExpander(
        Symbol icon,
        string header,
        string description,
        UIElement content) =>
        CreateSettingsExpander(icon, header, description, content, out _);

    public static Expander CreateSettingsExpander(
        Symbol icon,
        string header,
        string description,
        UIElement content,
        out TextBlock descriptionBlock)
    {
        var headerPanel = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = IconGap,
            Padding = new Thickness(0, 8, 0, 8),
            VerticalAlignment = VerticalAlignment.Center
        };
        headerPanel.Children.Add(new SymbolIcon(icon) { VerticalAlignment = VerticalAlignment.Center });

        descriptionBlock = new TextBlock { Text = description, Style = GetStyle(KeyCardDesc) };
        var textStack = new StackPanel { Spacing = 2, VerticalAlignment = VerticalAlignment.Center };
        textStack.Children.Add(new TextBlock { Text = header, Style = GetStyle(KeyCardTitle) });
        textStack.Children.Add(descriptionBlock);
        headerPanel.Children.Add(textStack);

        var exp = new Expander
        {
            MinHeight = CardMinHeight,
            HorizontalAlignment = HorizontalAlignment.Stretch,
            HorizontalContentAlignment = HorizontalAlignment.Stretch,
            Margin = new Thickness(0, 0, 0, CardGap),
            Header = headerPanel,
            IsExpanded = false,
            Content = content
        };
        if (GetStyle(KeySettingsExpander) is Style s) exp.Style = s;
        return exp;
    }

    public static Grid CreateExpanderRow(string header, string description, FrameworkElement control)
    {
        var grid = new Grid
        {
            MinHeight = 52,
            Padding = new Thickness(0, 8, 0, 8),
            ColumnSpacing = IconGap,
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };

        var textStack = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Spacing = 2 };
        textStack.Children.Add(new TextBlock { Text = header, Style = GetStyle(KeyCardTitle) });
        textStack.Children.Add(new TextBlock { Text = description, Style = GetStyle(KeyCardDesc) });
        Grid.SetColumn(textStack, 0);

        control.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(control, 1);
        grid.Children.Add(textStack);
        grid.Children.Add(control);
        return grid;
    }

    public static StackPanel CreateExpanderRowStack(IEnumerable<UIElement> rows)
    {
        var stack = new StackPanel { Spacing = 0 };
        bool first = true;
        foreach (var row in rows)
        {
            if (!first)
            {
                var divider = new Border { Height = 1, Margin = new Thickness(0, 2, 0, 2), Opacity = 0.5 };
                if (Application.Current.Resources.TryGetValue("DividerStrokeColorDefaultBrush", out var divBrush) && divBrush is Brush b)
                    divider.Background = b;
                stack.Children.Add(divider);
            }
            stack.Children.Add(row);
            first = false;
        }
        return stack;
    }

    public static Border CreateInfoTile(string label, string value, string sub)
    {
        var stack = new StackPanel { Spacing = 2 };
        stack.Children.Add(new TextBlock { Text = label, FontSize = 11, Opacity = 0.62 });
        stack.Children.Add(new TextBlock { Text = value, FontSize = 15, FontWeight = FontWeights.SemiBold, TextTrimming = TextTrimming.CharacterEllipsis });
        stack.Children.Add(new TextBlock { Text = sub, FontSize = 11, Opacity = 0.65, TextTrimming = TextTrimming.CharacterEllipsis });

        var card = new Border
        {
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(14, 10, 14, 10),
            Child = stack
        };
        ApplyCardSurface(card);
        return card;
    }

    public static Border CreatePill(string text, Color bg) => new()
    {
        Padding = new Thickness(8, 2, 8, 3),
        CornerRadius = new CornerRadius(10),
        VerticalAlignment = VerticalAlignment.Center,
        Background = new SolidColorBrush(bg),
        Child = new TextBlock
        {
            Text = text,
            FontSize = 11,
            FontWeight = FontWeights.SemiBold,
            Foreground = new SolidColorBrush(Colors.White)
        }
    };
}

internal sealed class BenchmarkRowUI
{
    public Border Root { get; }
    private readonly Border _statusHost;
    private readonly TextBlock _resultText;

    public BenchmarkRowUI(string tierTitle, string tierSub)
    {
        var grid = new Grid
        {
            ColumnSpacing = 12,
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = GridLength.Auto },
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };

        _statusHost = new Border
        {
            Width = 22,
            Height = 22,
            CornerRadius = new CornerRadius(11),
            VerticalAlignment = VerticalAlignment.Center,
            Background = new SolidColorBrush(Color.FromArgb(40, 130, 130, 130)),
            Child = new TextBlock
            {
                Text = "•",
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
                FontSize = 13,
                Opacity = 0.6
            }
        };
        Grid.SetColumn(_statusHost, 0);
        grid.Children.Add(_statusHost);

        var textStack = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Spacing = 1 };
        textStack.Children.Add(new TextBlock { Text = tierTitle, FontSize = 13, FontWeight = FontWeights.SemiBold });
        textStack.Children.Add(new TextBlock { Text = tierSub, FontSize = 11, Opacity = 0.62 });
        Grid.SetColumn(textStack, 1);
        grid.Children.Add(textStack);

        _resultText = new TextBlock
        {
            Text = "等待",
            FontSize = 12,
            Opacity = 0.6,
            VerticalAlignment = VerticalAlignment.Center
        };
        Grid.SetColumn(_resultText, 2);
        grid.Children.Add(_resultText);

        Root = new Border
        {
            CornerRadius = new CornerRadius(4),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(12, 8, 12, 8),
            Child = grid
        };
        AppTheme.ApplyCardSurface(Root);
    }

    public void SetRunning()
    {
        _statusHost.Background = new SolidColorBrush(Colors.Transparent);
        _statusHost.Child = new ProgressRing { IsActive = true, Width = 18, Height = 18 };
        _resultText.Text = "测试中...";
        _resultText.Opacity = 0.85;
        _resultText.Foreground = null;
    }

    public void SetDone(bool pass, string summary)
    {
        var color = pass ? AppTheme.SuccessGreen : AppTheme.WarningAmber;
        _statusHost.Background = new SolidColorBrush(color);
        _statusHost.Child = new TextBlock
        {
            Text = pass ? "✓" : "!",
            FontSize = 12,
            FontWeight = FontWeights.Bold,
            Foreground = new SolidColorBrush(Colors.White),
            HorizontalAlignment = HorizontalAlignment.Center,
            VerticalAlignment = VerticalAlignment.Center
        };
        _resultText.Text = summary;
        _resultText.Opacity = 1.0;
        _resultText.Foreground = new SolidColorBrush(color);
    }
}

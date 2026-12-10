using System;
using System.Collections.Generic;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Shapes;
using Windows.Foundation;
using Windows.UI;

namespace PyrowaveDisplay.Views;

/// <summary>
/// Single Windows 11 Task Manager style rolling area/line chart tile.
/// </summary>
internal sealed class MetricChartTile
{
    private const int MaxSamples = 60;
    private readonly Queue<double> _samples = new(MaxSamples);
    private readonly double _minScaleMax;
    private readonly string _unit;

    private readonly Canvas _canvas;
    private readonly Polygon _area;
    private readonly Polyline _line;
    private readonly TextBlock _valueText;
    private readonly TextBlock _scaleText;
    private readonly List<Line> _gridLines = [];

    public Border Root { get; }

    public MetricChartTile(string title, string unit, Color accent, double minScaleMax)
    {
        _unit = unit;
        _minScaleMax = minScaleMax;

        for (int i = 0; i < MaxSamples; i++) _samples.Enqueue(0.0);

        var header = new Grid
        {
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };
        var titleTb = new TextBlock { Text = title, FontSize = 12, FontWeight = FontWeights.SemiBold, Opacity = 0.88 };
        _valueText = new TextBlock
        {
            Text = $"0.0 {unit}",
            FontSize = 12,
            FontWeight = FontWeights.SemiBold,
            Foreground = new SolidColorBrush(accent)
        };
        Grid.SetColumn(titleTb, 0);
        Grid.SetColumn(_valueText, 1);
        header.Children.Add(titleTb);
        header.Children.Add(_valueText);

        _canvas = new Canvas { Height = 76, HorizontalAlignment = HorizontalAlignment.Stretch };
        _area = new Polygon
        {
            Fill = new SolidColorBrush(Color.FromArgb(48, accent.R, accent.G, accent.B))
        };
        _line = new Polyline
        {
            Stroke = new SolidColorBrush(accent),
            StrokeThickness = 1.6,
            StrokeLineJoin = PenLineJoin.Round
        };

        var gridBrush = new SolidColorBrush(Color.FromArgb(32, accent.R, accent.G, accent.B));
        for (int i = 0; i < 8; i++)
        {
            var gl = new Line { Stroke = gridBrush, StrokeThickness = 1 };
            _gridLines.Add(gl);
            _canvas.Children.Add(gl);
        }
        _canvas.Children.Add(_area);
        _canvas.Children.Add(_line);

        var chartBorder = new Border
        {
            BorderThickness = new Thickness(1),
            BorderBrush = new SolidColorBrush(Color.FromArgb(72, accent.R, accent.G, accent.B)),
            CornerRadius = new CornerRadius(3),
            Background = new SolidColorBrush(Color.FromArgb(14, accent.R, accent.G, accent.B)),
            Child = _canvas
        };

        _scaleText = new TextBlock
        {
            Text = $"上限 {minScaleMax:0} {unit} · 60 秒",
            FontSize = 11,
            Opacity = 0.58
        };

        var stack = new StackPanel { Spacing = 6 };
        stack.Children.Add(header);
        stack.Children.Add(chartBorder);
        stack.Children.Add(_scaleText);

        Root = new Border
        {
            CornerRadius = new CornerRadius(4),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(12, 10, 12, 10),
            Child = stack
        };
        AppTheme.ApplyCardSurface(Root);

        _canvas.SizeChanged += (_, _) => Redraw();
    }

    public void Push(double value)
    {
        if (_samples.Count >= MaxSamples) _samples.Dequeue();
        _samples.Enqueue(Math.Max(0.0, value));
        _valueText.Text = $"{value:0.0} {_unit}";
        Redraw();
    }

    public void Reset()
    {
        _samples.Clear();
        for (int i = 0; i < MaxSamples; i++) _samples.Enqueue(0.0);
        _valueText.Text = $"-- {_unit}";
        Redraw();
    }

    private void Redraw()
    {
        double w = _canvas.ActualWidth;
        double h = _canvas.ActualHeight;
        if (w <= 4 || h <= 4) return;

        for (int r = 0; r < 3; r++)
        {
            double y = h * (r + 1) / 4.0;
            var gl = _gridLines[r];
            gl.X1 = 0; gl.Y1 = y; gl.X2 = w; gl.Y2 = y;
        }
        for (int c = 0; c < 5; c++)
        {
            double x = w * (c + 1) / 6.0;
            var gl = _gridLines[3 + c];
            gl.X1 = x; gl.Y1 = 0; gl.X2 = x; gl.Y2 = h;
        }

        double maxVal = _minScaleMax;
        foreach (var v in _samples)
        {
            if (v * 1.15 > maxVal) maxVal = Math.Ceiling(v * 1.15);
        }
        _scaleText.Text = $"上限 {maxVal:0} {_unit} · 60 秒";

        var linePts = new PointCollection();
        var areaPts = new PointCollection { new Point(0, h) };

        int idx = 0;
        int count = _samples.Count;
        double dx = count > 1 ? w / (count - 1) : w;
        foreach (var v in _samples)
        {
            double x = idx * dx;
            double ratio = Math.Clamp(v / maxVal, 0.0, 1.0);
            double y = h - ratio * (h - 4) - 2;
            var pt = new Point(x, y);
            linePts.Add(pt);
            areaPts.Add(pt);
            idx++;
        }
        areaPts.Add(new Point(w, h));

        _line.Points = linePts;
        _area.Points = areaPts;
    }
}

/// <summary>
/// 2x2 Task Manager style real-time telemetry panel:
/// Host Encode Latency, USB Link Latency, Client Decode Latency, and Bitrate/Utilization.
/// </summary>
internal sealed class PerformanceMonitorPanel
{
    private readonly MetricChartTile _encodeTile;
    private readonly MetricChartTile _linkTile;
    private readonly MetricChartTile _decodeTile;
    private readonly MetricChartTile _bitrateTile;
    private readonly TextBlock _statTotalLat;
    private readonly TextBlock _statFps;
    private readonly TextBlock _statHostGpu;
    private readonly TextBlock _statClientGpu;

    public StackPanel Root { get; }

    public PerformanceMonitorPanel()
    {
        _encodeTile = new MetricChartTile("本机编码延迟", "ms", Color.FromArgb(255, 0, 148, 255), 8.0);
        _linkTile = new MetricChartTile("USB 链路延迟", "ms", Color.FromArgb(255, 16, 185, 129), 10.0);
        _decodeTile = new MetricChartTile("设备解码延迟", "ms", Color.FromArgb(255, 168, 85, 247), 8.0);
        _bitrateTile = new MetricChartTile("实时码率", "Mbps", Color.FromArgb(255, 245, 158, 11), 200.0);

        var grid = new Grid { ColumnSpacing = 8, RowSpacing = 8 };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

        Grid.SetRow(_encodeTile.Root, 0); Grid.SetColumn(_encodeTile.Root, 0);
        Grid.SetRow(_linkTile.Root, 0); Grid.SetColumn(_linkTile.Root, 1);
        Grid.SetRow(_decodeTile.Root, 1); Grid.SetColumn(_decodeTile.Root, 0);
        Grid.SetRow(_bitrateTile.Root, 1); Grid.SetColumn(_bitrateTile.Root, 1);

        grid.Children.Add(_encodeTile.Root);
        grid.Children.Add(_linkTile.Root);
        grid.Children.Add(_decodeTile.Root);
        grid.Children.Add(_bitrateTile.Root);

        static StackPanel MakeStat(string label, out TextBlock val)
        {
            val = new TextBlock { Text = "--", FontSize = 15, FontWeight = FontWeights.SemiBold };
            var sp = new StackPanel { Spacing = 1 };
            sp.Children.Add(new TextBlock { Text = label, FontSize = 11, Opacity = 0.62 });
            sp.Children.Add(val);
            return sp;
        }

        var footerGrid = new Grid { Margin = new Thickness(4, 8, 4, 2), ColumnSpacing = 12 };
        for (int i = 0; i < 4; i++) footerGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        var s0 = MakeStat("管线延迟", out _statTotalLat); Grid.SetColumn(s0, 0);
        var s1 = MakeStat("实时帧率", out _statFps); Grid.SetColumn(s1, 1);
        var s2 = MakeStat("本机编码占用", out _statHostGpu); Grid.SetColumn(s2, 2);
        var s3 = MakeStat("设备解码占用", out _statClientGpu); Grid.SetColumn(s3, 3);
        footerGrid.Children.Add(s0);
        footerGrid.Children.Add(s1);
        footerGrid.Children.Add(s2);
        footerGrid.Children.Add(s3);

        Root = new StackPanel { Spacing = 6, Padding = new Thickness(0, 6, 0, 2) };
        Root.Children.Add(grid);
        Root.Children.Add(footerGrid);
    }

    public void PushSample(double encMs, double linkMs, double decMs, double mbps, double fps, double hostGpuPct, double clientGpuPct)
    {
        _encodeTile.Push(encMs);
        _linkTile.Push(linkMs);
        _decodeTile.Push(decMs);
        _bitrateTile.Push(mbps);

        _statTotalLat.Text = $"{encMs + linkMs + decMs:0.0} ms";
        _statFps.Text = $"{fps:0.0} fps";
        _statHostGpu.Text = $"{hostGpuPct:0}%";
        _statClientGpu.Text = $"{clientGpuPct:0}%";
    }

    public void Reset()
    {
        _encodeTile.Reset();
        _linkTile.Reset();
        _decodeTile.Reset();
        _bitrateTile.Reset();
        _statTotalLat.Text = "--";
        _statFps.Text = "--";
        _statHostGpu.Text = "--";
        _statClientGpu.Text = "--";
    }
}

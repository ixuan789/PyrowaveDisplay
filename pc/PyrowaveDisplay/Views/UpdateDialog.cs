using System;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using PyrowaveDisplay.Services;

namespace PyrowaveDisplay.Views;

internal static class UpdateDialog
{
    public static async Task<bool> ShowAsync(
        XamlRoot xamlRoot,
        UpdateCheckResult update,
        bool isStreaming,
        UpdateChannel initialChannel,
        Action<UpdateChannel> onChannelChanged,
        Action<string> log,
        Func<Task> stopStreamingAsync,
        Action requestAppExit)
    {
        var dispatcher = DispatcherQueue.GetForCurrentThread();
        var selectedChannel = initialChannel;
        var root = new StackPanel { Spacing = 12, MinWidth = 420 };

        // ---- Version summary card ----
        var verRow = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = 8,
            VerticalAlignment = VerticalAlignment.Center
        };
        verRow.Children.Add(new TextBlock
        {
            Text = UpdateService.DisplayVersion,
            FontSize = 15,
            Opacity = 0.7,
            VerticalAlignment = VerticalAlignment.Center
        });
        verRow.Children.Add(new TextBlock
        {
            Text = "→",
            FontSize = 15,
            Opacity = 0.55,
            VerticalAlignment = VerticalAlignment.Center
        });
        verRow.Children.Add(new TextBlock
        {
            Text = update.LatestDisplayVersion,
            FontSize = 17,
            FontWeight = FontWeights.SemiBold,
            VerticalAlignment = VerticalAlignment.Center
        });

        string metaParts = "";
        if (!string.IsNullOrWhiteSpace(update.PublishedAtText))
            metaParts = $"发布于 {update.PublishedAtText}";
        if (update.HasDownloadAsset && update.AssetSizeBytes > 0)
            metaParts = string.IsNullOrEmpty(metaParts)
                ? $"安装包 {UpdateService.FormatBytes(update.AssetSizeBytes)}"
                : $"{metaParts}  ·  安装包 {UpdateService.FormatBytes(update.AssetSizeBytes)}";

        var summaryStack = new StackPanel { Spacing = 4 };
        summaryStack.Children.Add(verRow);
        if (!string.IsNullOrEmpty(metaParts))
        {
            summaryStack.Children.Add(new TextBlock
            {
                Text = metaParts,
                FontSize = 12,
                Opacity = 0.65
            });
        }
        if (isStreaming)
        {
            summaryStack.Children.Add(new TextBlock
            {
                Text = "当前正在投屏，应用更新时将自动断开连接并重启程序。",
                FontSize = 12,
                Foreground = new SolidColorBrush(AppTheme.WarningAmber),
                TextWrapping = TextWrapping.Wrap
            });
        }

        var summaryCard = new Border
        {
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(14, 10, 14, 10),
            Child = summaryStack
        };
        AppTheme.ApplyCardSurface(summaryCard);
        root.Children.Add(summaryCard);

        // ---- Release notes ----
        root.Children.Add(new TextBlock
        {
            Text = "更新说明",
            FontSize = 13,
            FontWeight = FontWeights.SemiBold,
            Opacity = 0.85
        });

        string notesText = string.IsNullOrWhiteSpace(update.ReleaseNotes)
            ? "该发行版未附带详细更新说明，可前往 GitHub Release 页面查看更多信息。"
            : update.ReleaseNotes;

        var notesBox = new Border
        {
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(12, 10, 12, 10),
            Child = new ScrollViewer
            {
                MaxHeight = 200,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                Content = new TextBlock
                {
                    Text = notesText,
                    FontSize = 12.5,
                    TextWrapping = TextWrapping.Wrap,
                    IsTextSelectionEnabled = true,
                    Opacity = 0.88
                }
            }
        };
        AppTheme.ApplyCardSurface(notesBox);
        root.Children.Add(notesBox);

        // ---- Download channel selector ----
        ComboBox? channelCombo = null;
        if (update.HasDownloadAsset)
        {
            channelCombo = AppTheme.CreateComboBox("GitHub 官方", "ghfast.top 镜像加速");
            channelCombo.Width = 200;
            channelCombo.SelectedIndex = Math.Clamp((int)initialChannel, 0, 1);
            channelCombo.SelectionChanged += (_, _) =>
            {
                selectedChannel = channelCombo.SelectedIndex == 1 ? UpdateChannel.Ghfast : UpdateChannel.GitHub;
                onChannelChanged(selectedChannel);
            };

            var chGrid = new Grid
            {
                ColumnSpacing = 12,
                ColumnDefinitions =
                {
                    new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                    new ColumnDefinition { Width = GridLength.Auto }
                }
            };
            var chLabel = new TextBlock
            {
                Text = "下载渠道",
                FontSize = 13,
                VerticalAlignment = VerticalAlignment.Center,
                Opacity = 0.85
            };
            Grid.SetColumn(chLabel, 0);
            Grid.SetColumn(channelCombo, 1);
            chGrid.Children.Add(chLabel);
            chGrid.Children.Add(channelCombo);
            root.Children.Add(chGrid);
        }

        // ---- Download / apply progress ----
        var progressStatus = new TextBlock { FontSize = 12.5, TextWrapping = TextWrapping.Wrap };
        var progressBar = new ProgressBar { Minimum = 0, Maximum = 100, Value = 0 };
        var progressDetail = new TextBlock { FontSize = 11.5, Opacity = 0.65 };
        var progressPanel = new StackPanel
        {
            Spacing = 6,
            Visibility = Visibility.Collapsed
        };
        progressPanel.Children.Add(progressStatus);
        progressPanel.Children.Add(progressBar);
        progressPanel.Children.Add(progressDetail);
        root.Children.Add(progressPanel);

        var errorText = new TextBlock
        {
            FontSize = 12,
            Foreground = new SolidColorBrush(AppTheme.DangerRed),
            TextWrapping = TextWrapping.Wrap,
            Visibility = Visibility.Collapsed
        };
        root.Children.Add(errorText);

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            Title = $"发现新版本 {update.LatestDisplayVersion}",
            Content = root,
            PrimaryButtonText = update.HasDownloadAsset ? "立即下载并更新" : "前往 GitHub 下载",
            SecondaryButtonText = update.HasDownloadAsset ? "打开 Release 页面" : "",
            CloseButtonText = "稍后",
            DefaultButton = ContentDialogButton.Primary
        };

        CancellationTokenSource? downloadCts = null;
        bool isDownloading = false;
        bool updateLaunched = false;

        dialog.SecondaryButtonClick += (_, _) =>
        {
            UpdateService.OpenUrl(update.HtmlUrl);
        };

        dialog.CloseButtonClick += (_, _) =>
        {
            if (isDownloading)
            {
                try { downloadCts?.Cancel(); } catch { }
            }
        };

        dialog.PrimaryButtonClick += async (sender, args) =>
        {
            if (!update.HasDownloadAsset)
            {
                UpdateService.OpenUrl(update.HtmlUrl);
                return;
            }

            if (isDownloading)
            {
                args.Cancel = true;
                return;
            }

            args.Cancel = true;
            isDownloading = true;
            downloadCts = new CancellationTokenSource();
            var ct = downloadCts.Token;

            sender.IsPrimaryButtonEnabled = false;
            sender.IsSecondaryButtonEnabled = false;
            if (channelCombo is not null) channelCombo.IsEnabled = false;
            sender.CloseButtonText = "取消下载";
            errorText.Visibility = Visibility.Collapsed;
            progressPanel.Visibility = Visibility.Visible;
            progressStatus.Text = $"正在通过 {UpdateService.GetChannelDisplayName(selectedChannel)} 下载 {update.AssetName}...";
            progressBar.IsIndeterminate = update.AssetSizeBytes <= 0;
            progressBar.Value = 0;
            progressDetail.Text = "正在连接下载服务器...";

            log($"开始下载更新包：{update.AssetName} ({update.LatestDisplayVersion}，渠道：{UpdateService.GetChannelDisplayName(selectedChannel)})");

            var progress = new Progress<UpdateDownloadProgress>(p =>
            {
                dispatcher.TryEnqueue(() =>
                {
                    if (p.Phase == "Extracting")
                    {
                        progressStatus.Text = "正在解压更新包...";
                        progressBar.IsIndeterminate = true;
                        progressDetail.Text = "请稍候";
                        return;
                    }

                    if (p.TotalBytes > 0)
                    {
                        double pct = Math.Clamp(p.BytesReceived * 100.0 / p.TotalBytes, 0, 100);
                        progressBar.IsIndeterminate = false;
                        progressBar.Value = pct;
                        string speed = p.BytesPerSecond > 0 ? $" · {UpdateService.FormatBytes((long)p.BytesPerSecond)}/s" : "";
                        progressDetail.Text = $"{UpdateService.FormatBytes(p.BytesReceived)} / {UpdateService.FormatBytes(p.TotalBytes)} ({pct:0}%){speed}";
                    }
                    else
                    {
                        progressBar.IsIndeterminate = true;
                        progressDetail.Text = $"已下载 {UpdateService.FormatBytes(p.BytesReceived)}";
                    }
                });
            });

            var (ok, payloadDir, err) = await UpdateService.DownloadAndPrepareUpdateAsync(update, selectedChannel, progress, ct);
            if (!ok)
            {
                isDownloading = false;
                downloadCts.Dispose();
                downloadCts = null;

                if (!ct.IsCancellationRequested)
                {
                    log($"下载更新失败：{err}");
                    progressPanel.Visibility = Visibility.Collapsed;
                    errorText.Text = err;
                    errorText.Visibility = Visibility.Visible;
                    sender.IsPrimaryButtonEnabled = true;
                    sender.IsSecondaryButtonEnabled = true;
                    if (channelCombo is not null) channelCombo.IsEnabled = true;
                    sender.CloseButtonText = "关闭";
                }
                return;
            }

            progressStatus.Text = "准备应用更新并重启程序...";
            progressBar.IsIndeterminate = true;
            progressDetail.Text = "正在释放文件占用";

            try
            {
                await stopStreamingAsync();
            }
            catch { }

            var (started, cancelled, launchErr) = UpdateService.LaunchSelfUpdateHelper(payloadDir);
            if (!started)
            {
                isDownloading = false;
                downloadCts.Dispose();
                downloadCts = null;

                progressPanel.Visibility = Visibility.Collapsed;
                errorText.Text = cancelled ? "已取消权限授权，你可以点击重试或手动打开 Release 页面更新。" : launchErr;
                errorText.Visibility = Visibility.Visible;
                sender.IsPrimaryButtonEnabled = true;
                sender.IsSecondaryButtonEnabled = true;
                if (channelCombo is not null) channelCombo.IsEnabled = true;
                sender.CloseButtonText = "关闭";
                log($"启动更新器失败：{errorText.Text}");
                return;
            }

            updateLaunched = true;
            isDownloading = false;
            downloadCts.Dispose();
            downloadCts = null;

            log($"已启动自动更新，正在退出当前进程以升级到 {update.LatestDisplayVersion}...");
            sender.Hide();
            requestAppExit();
        };

        await dialog.ShowAsync();
        return updateLaunched;
    }
}

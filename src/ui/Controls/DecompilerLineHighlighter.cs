using System.Windows;
using System.Windows.Media;
using ICSharpCode.AvalonEdit.Rendering;

namespace KernelFlirt.UI.Controls;

/// <summary>
/// Paints the background of one line in the decompiler view: the line that
/// belongs to the instruction selected in the disassembly.
/// </summary>
public sealed class DecompilerLineHighlighter : IBackgroundRenderer
{
    private readonly TextView _view;
    private readonly FrameworkElement _themeSource;

    public DecompilerLineHighlighter(TextView view, FrameworkElement themeSource)
    {
        _view = view;
        _themeSource = themeSource;
    }

    /// <summary>1-based line to highlight, 0 = none.</summary>
    public int Line { get; private set; }

    public KnownLayer Layer => KnownLayer.Background;

    public void SetLine(int line)
    {
        if (line == Line) return;
        Line = line;
        _view.InvalidateLayer(Layer);
    }

    public void Draw(TextView textView, DrawingContext drawingContext)
    {
        if (Line <= 0 || textView.Document == null || Line > textView.Document.LineCount) return;
        var visual = textView.GetVisualLine(Line);
        if (visual == null) return;  // scrolled out of view
        var brush = _themeSource.TryFindResource("DsmCurrentLineBrush") as Brush
                    ?? new SolidColorBrush(Color.FromArgb(0x60, 0x26, 0x4F, 0x78));
        double y = visual.VisualTop - textView.ScrollOffset.Y;
        drawingContext.DrawRectangle(brush, null, new Rect(0, y, textView.ActualWidth, visual.Height));
    }
}

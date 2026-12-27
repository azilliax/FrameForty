// SPDX-License-Identifier: GPL-2.0-only
// Small WPF helpers: change notification, commands and value converters.
using System;
using System.ComponentModel;
using System.Globalization;
using System.Runtime.CompilerServices;
using System.Windows;
using System.Windows.Data;
using System.Windows.Input;

namespace FrameForty
{
    /// Base for bound objects: Raise announces a property change, SetField sets a field and
    /// announces it if the value changed.
    abstract class Observable : INotifyPropertyChanged
    {
        public event PropertyChangedEventHandler PropertyChanged;

        protected void Raise([CallerMemberName] string name = null)
        {
            var h = PropertyChanged;
            if (h != null) h(this, new PropertyChangedEventArgs(name));
        }

        protected bool SetField<T>(ref T field, T value, [CallerMemberName] string name = null)
        {
            if (Equals(field, value)) return false;
            field = value;
            Raise(name);
            return true;
        }
    }

    /// A command from an action and an optional "can run" test, which WPF asks again whenever
    /// it re-checks commands (CommandManager.RequerySuggested).
    sealed class Command : ICommand
    {
        readonly Action run;
        readonly Func<bool> can;

        public Command(Action run, Func<bool> can = null)
        {
            this.run = run;
            this.can = can;
        }

        public event EventHandler CanExecuteChanged
        {
            add { CommandManager.RequerySuggested += value; }
            remove { CommandManager.RequerySuggested -= value; }
        }

        public bool CanExecute(object parameter) { return can == null || can(); }
        public void Execute(object parameter) { if (CanExecute(parameter)) run(); }
    }

    /// Visible when the value is "true": a true bool, a non-null object, a non-empty string or
    /// a positive count. "invert" as the parameter turns it round.
    sealed class VisibleWhen : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            bool on;
            if (value is bool) on = (bool)value;
            else if (value is int) on = (int)value > 0;
            else if (value is string) on = ((string)value).Length > 0;
            else on = value != null;
            if ((parameter as string) == "invert") on = !on;
            return on ? Visibility.Visible : Visibility.Collapsed;
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
        {
            throw new NotSupportedException();
        }
    }

    /// For radio buttons bound to one property: checked when the value equals the parameter.
    /// Setting it back works only for FilmChoice, the one property it's used for.
    sealed class EqualsParameter : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return value != null && value.ToString() == (string)parameter;
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return (bool)value ? Enum.Parse(typeof(FilmChoice), (string)parameter) : Binding.DoNothing;
        }
    }

    /// Log lines: errors red, warnings orange, the rest in the normal text colour.
    sealed class LevelBrush : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            int level = (int)value;
            if (level >= Engine.LOG_ERROR) return System.Windows.Media.Brushes.Firebrick;
            if (level == Engine.LOG_WARNING) return System.Windows.Media.Brushes.DarkOrange;
            return SystemColors.WindowTextBrush;
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
        {
            throw new NotSupportedException();
        }
    }
}

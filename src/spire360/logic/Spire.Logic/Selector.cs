// HeadlessCardSelector ported from sts2-cli's RunSimulator.cs
// (https://github.com/Garglemesh/sts2-cli, MIT, (c) 2025 Hao Wu).
//
// Spire360 change: the synchronous GetSelectedCardReward no longer blocks on
// a ManualResetEventSlim (impossible on one thread). It reports the decision
// point and runs a nested command loop until the reply arrives.
using MegaCrit.Sts2.Core.CardSelection;
using MegaCrit.Sts2.Core.Entities.CardRewardAlternatives;
using MegaCrit.Sts2.Core.Entities.Cards;
using MegaCrit.Sts2.Core.Models;
using MegaCrit.Sts2.Core.TestSupport;

namespace Spire.Logic;

public partial class RunDriver
{
    /// <summary>
    /// Set by Program: emits the current decision point, then processes
    /// commands until the predicate turns false (the pending choice was made).
    /// </summary>
    internal static Action<Func<bool>>? NestedDecisionLoop;

    /// <summary>Opens a bundle_select decision (Scroll Boxes: pick 1 of N packs).</summary>
    internal Task<IEnumerable<CardModel>> BeginBundleSelection(IReadOnlyList<IReadOnlyList<CardModel>> bundles)
    {
        if (bundles.Count == 0)
            return Task.FromResult<IEnumerable<CardModel>>(Array.Empty<CardModel>());
        _pendingBundles = bundles;
        _pendingBundleTcs = new TaskCompletionSource<IEnumerable<CardModel>>();
        Log($"Bundle selection pending: {bundles.Count} packs");
        return _pendingBundleTcs.Task;
    }

    /// <summary>
    /// Card selector that creates a pending selection decision point.
    /// When the game needs the player to choose cards (upgrade, remove, transform),
    /// this stores the options and returns a task the next command completes.
    /// </summary>
    internal class HeadlessCardSelector : MegaCrit.Sts2.Core.TestSupport.ICardSelector
    {
        public List<CardModel>? PendingOptions { get; private set; }
        public int PendingMinSelect { get; private set; }
        public int PendingMaxSelect { get; private set; }
        public string PendingPrompt { get; private set; } = "";
        private TaskCompletionSource<IEnumerable<CardModel>>? _pendingTcs;

        public bool HasPending => _pendingTcs != null && !_pendingTcs.Task.IsCompleted;

        // The screen the game would open for the pending selection and its
        // prompt (from the CardSelectCmd entry point, see Annotate).
        public string? PendingKind { get; private set; }
        public string? PendingPromptText { get; private set; }
        public bool PendingCancelable { get; private set; }
        public bool PendingManualConfirm { get; private set; }
        private (string kind, string? prompt, bool cancelable, bool manual)? _next;
        // FromDeckForEnchantment's enchantment and amount (the screen's
        // EnchantmentDescriptionContainer)
        public (EnchantmentModel model, int amount)? PendingEnchantment { get; private set; }
        private (EnchantmentModel model, int amount)? _nextEnchantment;
        // FromDeckForTransformation's card-to-transformation (NDeckTransform-
        // SelectScreen's preview of what each pick becomes; null: a random
        // card, CardTransformation(original))
        public Func<CardModel, CardTransformation>? PendingTransform { get; private set; }
        private Func<CardModel, CardTransformation>? _nextTransform;
        // CardSelectorPrefs.ShouldGlowGold (FromHandForDiscard: the Sly cards),
        // NPlayerHand.SelectModeGoldGlowOverride while the hand selects
        public Func<CardModel, bool>? PendingGoldGlow { get; private set; }
        private Func<CardModel, bool>? _nextGoldGlow;
        private bool _nextMustPick;

        /// <summary>
        /// After a CardSelectCmd entry point returns: label the selection it
        /// opened. Most open it before returning (it is pending now); one
        /// still running (an await before its selector call) labels the next.
        /// </summary>
        public void Annotate(string kind, object?[] args, object? result)
        {
            string? prompt = null;
            bool cancelable = false, manual = false;
            Func<CardModel, bool>? goldGlow = null;
            foreach (var a in args)
            {
                if (a is CardSelectorPrefs prefs)
                {
                    try { prompt = prefs.Prompt?.GetFormattedText(); } catch { }
                    cancelable = prefs.Cancelable;
                    manual = prefs.RequireManualConfirmation;
                    goldGlow = prefs.ShouldGlowGold;
                    break;
                }
            }
            // FromHandForUpgrade: NPlayerHand's own prefs
            if (kind == "hand_upgrade" && prompt == null)
            {
                try { prompt = new MegaCrit.Sts2.Core.Localization.LocString("gameplay_ui", "CHOOSE_CARD_UPGRADE_HEADER").GetFormattedText(); } catch { }
            }
            // FromChooseACardScreen(context, cards, player, canSkip): the
            // selector is asked for 0 to 1 cards either way; the screen
            // (NChooseACardSelectionScreen) offers its skip only with canSkip,
            // so without it one card must be taken (the Knowledge Demon's curses)
            bool mustPick = false;
            if (kind == "choose_a_card")
            {
                mustPick = true;
                foreach (var a in args)
                    if (a is bool canSkip) mustPick = !canSkip;
            }
            Func<CardModel, CardTransformation>? transform = null;
            if (kind == "transform")
            {
                foreach (var a in args)
                    if (a is Func<CardModel, CardTransformation> f) transform = f;
                transform ??= c => new CardTransformation(c);
            }
            (EnchantmentModel, int)? enchantment = null;
            if (kind == "enchant")
                for (int i = 0; i + 1 < args.Length; ++i)
                    if (args[i] is EnchantmentModel e && args[i + 1] is int amount)
                        enchantment = (e, amount);
            if (HasPending)
            {
                PendingKind = kind;
                PendingPromptText = prompt;
                PendingCancelable = cancelable;
                PendingManualConfirm = manual;
                PendingEnchantment = enchantment;
                PendingTransform = transform;
                PendingGoldGlow = goldGlow;
                if (mustPick && PendingOptions?.Count > 0) PendingMinSelect = Math.Max(PendingMinSelect, 1);
            }
            else if (result is Task t && !t.IsCompleted)
            {
                _next = (kind, prompt, cancelable, manual);
                _nextEnchantment = enchantment;
                _nextTransform = transform;
                _nextGoldGlow = goldGlow;
                _nextMustPick = mustPick;
            }
        }

        public Task<IEnumerable<CardModel>> GetSelectedCards(
            IEnumerable<CardModel> options, int minSelect, int maxSelect)
        {
            var optList = options.ToList();
            if (optList.Count == 0)
                return Task.FromResult<IEnumerable<CardModel>>(Array.Empty<CardModel>());

            // If only one option and minSelect requires it, auto-select
            if (optList.Count == 1 && minSelect >= 1)
                return Task.FromResult<IEnumerable<CardModel>>(optList);

            PendingOptions = optList;
            PendingMinSelect = minSelect;
            PendingMaxSelect = maxSelect;
            PendingKind = _next?.kind;
            PendingPromptText = _next?.prompt;
            PendingCancelable = _next?.cancelable ?? false;
            PendingManualConfirm = _next?.manual ?? false;
            PendingEnchantment = _nextEnchantment;
            PendingTransform = _nextTransform;
            PendingGoldGlow = _nextGoldGlow;
            _next = null;
            _nextEnchantment = null;
            _nextTransform = null;
            _nextGoldGlow = null;
            if (_nextMustPick) PendingMinSelect = Math.Max(minSelect, 1);
            _nextMustPick = false;
            _pendingTcs = new TaskCompletionSource<IEnumerable<CardModel>>();
            Spire.Logic.Log.Info($"Card selection pending: {optList.Count} options, select {minSelect}-{maxSelect}");
            return _pendingTcs.Task;
        }

        public void ResolvePending(IEnumerable<CardModel> selected)
        {
            // Clear first: completing the TCS runs continuations (via the queue)
            // that may open the next selection.
            var tcs = _pendingTcs;
            PendingOptions = null;
            _pendingTcs = null;
            tcs?.TrySetResult(selected);
        }

        public void ResolvePendingByIndices(int[] indices)
        {
            if (PendingOptions == null) return;
            var selected = indices
                .Where(i => i >= 0 && i < PendingOptions.Count)
                .Select(i => PendingOptions[i])
                .ToList();
            ResolvePending(selected);
        }

        public void CancelPending() => ResolvePending(Array.Empty<CardModel>());

        // Pending card reward from events. The game calls this synchronously.
        public List<CardCreationResult>? PendingRewardCards { get; private set; }
        // CardRewardAlternative.Generate's list for them: Skip (CanSkip),
        // Reroll (Driftwood), Sacrifice (Pael's Wing): the screen's buttons
        public List<CardRewardAlternative>? PendingRewardAlternatives { get; private set; }
        private int _rewardChoice = -1;
        private int _rewardAlternative = -1;
        // The OnSelect whose Reroll was taken (its alternatives list): the
        // screen's buttons are generated again without it (CanReroll false)
        private object? _rerolledIn;
        private bool _rewardResolved;

        // NOTE: ICardSelector.GetSelectedCardReward return type has churned across STS2 builds:
        //   build 23372702 → CardRewardSelection struct { CardModel card; CardRewardAlternative alternative }
        //   a later build  → CardModel directly
        //   v0.107.1       → CardRewardSelection struct again (current target)
        // CardReward.OnSelect interprets: non-null card → take that card; null card → skip (no card kept).
        public CardRewardSelection GetSelectedCardReward(
            IReadOnlyList<CardCreationResult> options,
            IReadOnlyList<CardRewardAlternative> alternatives)
        {
            if (options.Count == 0) return default;  // Skip

            PendingRewardCards = options.ToList();
            PendingRewardAlternatives = alternatives
                .Where(a => !(a.OptionId == "REROLL" && ReferenceEquals(alternatives, _rerolledIn))).ToList();
            _rewardChoice = -1;
            _rewardAlternative = -1;
            _rewardResolved = false;
            // NCardRewardSelectionScreen.RefreshOptions: the relics that changed
            // a card flash as the cards are shown (again after a reroll)
            foreach (var option in options)
                foreach (var relic in option.ModifyingRelics) relic.Flash();
            Spire.Logic.Log.Info($"Card reward pending: {options.Count} cards (nested decision)");

            if (NestedDecisionLoop != null)
                NestedDecisionLoop(() => !_rewardResolved);
            else
                Spire.Logic.Log.Warn("no nested decision loop; skipping the card reward");

            var choice = _rewardChoice;
            var alternative = _rewardAlternative;
            var shown = PendingRewardAlternatives;
            PendingRewardCards = null;
            PendingRewardAlternatives = null;

            if (alternative >= 0 && alternative < shown.Count)
            {
                if (shown[alternative].OptionId == "REROLL") _rerolledIn = alternatives;
                return new CardRewardSelection { alternative = shown[alternative] };
            }
            if (choice >= 0 && choice < options.Count)
                return new CardRewardSelection { card = options[choice].Card };
            return default;  // Skip (no card kept)
        }

        public bool HasPendingReward => PendingRewardCards != null && !_rewardResolved;

        public void ResolveReward(int index)
        {
            _rewardChoice = index;
            _rewardResolved = true;
        }

        /// <summary>One of the screen's alternatives (Reroll, Sacrifice, Skip).</summary>
        public void ResolveRewardAlternative(int index)
        {
            _rewardChoice = -1;
            _rewardAlternative = index;
            _rewardResolved = true;
        }

        public void SkipReward()
        {
            _rewardChoice = -1;
            _rewardResolved = true;
        }
    }
}

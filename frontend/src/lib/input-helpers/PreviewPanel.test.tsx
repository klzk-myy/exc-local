import { render, renderHook, screen, waitFor } from '@testing-library/react';
import { describe, expect, it, vi } from 'vitest';

import { ApiError, type ApiClient } from '@/lib/api';

import {
  PreviewPanel,
  severityForRisk,
  useOrderPreview,
  type OrderPreviewState,
} from './PreviewPanel';
import type { OrderPreviewResult } from './preview';

const RESULT: OrderPreviewResult = {
  estimated_base_qty: '1000',
  estimated_quote_qty: '1085',
  margin: '36.17',
  commission_estimate: '0.10',
  spread_estimate: '0.00005',
  risk_level: 'LOW',
  warnings: [],
  active_filters: [],
  binding: false,
};

const REQ = { symbol: 'EUR/USD', side: 'BUY' as const, type: 'MARKET', quantity: '1000' };

function stateOf(partial: Partial<OrderPreviewState>): OrderPreviewState {
  return { result: null, error: null, pending: false, notImplemented: false, ...partial };
}

describe('severityForRisk', () => {
  it('maps the three levels and defaults unknowns to LOW', () => {
    expect(severityForRisk('HIGH')).toBe('HIGH');
    expect(severityForRisk('MEDIUM')).toBe('MEDIUM');
    expect(severityForRisk('LOW')).toBe('LOW');
    expect(severityForRisk('UNKNOWN')).toBe('LOW');
  });
});

describe('<PreviewPanel>', () => {
  it('renders the not-implemented stub surface', () => {
    render(<PreviewPanel state={stateOf({ notImplemented: true })} />);
    expect(screen.getByText(/unavailable on this gateway/)).toBeInTheDocument();
  });

  it('renders the rejection with the §23 code when it is an ApiError', () => {
    const err = new ApiError({
      type: 'error',
      error: 'INSUFFICIENT_MARGIN',
      message: 'margin too small',
      status: 422,
    });
    render(<PreviewPanel state={stateOf({ error: err })} />);
    expect(screen.getByText(/Preview rejected \[INSUFFICIENT_MARGIN\]/)).toBeInTheDocument();
    expect(screen.getByText(/margin too small/)).toBeInTheDocument();
  });

  it('renders a plain rejection without a code suffix', () => {
    render(<PreviewPanel state={stateOf({ error: new Error('offline') })} />);
    expect(screen.getByText(/^Preview rejected: offline$/)).toBeInTheDocument();
  });

  it('renders idle and pending placeholders when no result exists', () => {
    const { rerender } = render(<PreviewPanel state={stateOf({})} />);
    expect(screen.getByText(/Enter an order to preview/)).toBeInTheDocument();
    rerender(<PreviewPanel state={stateOf({ pending: true })} />);
    expect(screen.getByText(/Computing preview/)).toBeInTheDocument();
  });

  it('renders the full result with risk badge, filters and warnings', () => {
    const r: OrderPreviewResult = {
      ...RESULT,
      risk_level: 'HIGH',
      warnings: ['wider than usual spread'],
      active_filters: ['MAX_SPREAD'],
    };
    render(<PreviewPanel state={stateOf({ result: r })} />);
    expect(screen.getByText('HIGH RISK')).toBeInTheDocument();
    expect(screen.getByText('1085.00000000')).toBeInTheDocument();
    expect(screen.getByText('36.17000000')).toBeInTheDocument();
    expect(screen.getByText('MAX_SPREAD')).toBeInTheDocument();
    expect(screen.getByText(/wider than usual spread/)).toBeInTheDocument();
  });
});

describe('useOrderPreview', () => {
  it('is inert when the request is null', () => {
    const post = vi.fn();
    const api = { post } as unknown as ApiClient;
    const { result } = renderHook(() => useOrderPreview(api, null));
    expect(result.current).toEqual(stateOf({}));
    expect(post).not.toHaveBeenCalled();
  });

  it('debounces into a result and keeps the last response', async () => {
    const post = vi.fn().mockResolvedValue(RESULT);
    const api = { post } as unknown as ApiClient;
    const { result } = renderHook(() => useOrderPreview(api, REQ));
    await waitFor(() => expect(result.current.result).toEqual(RESULT), { timeout: 1000 });
    expect(post).toHaveBeenCalledWith('/orders/test', REQ);
    expect(result.current.error).toBeNull();
    expect(result.current.pending).toBe(false);
  });

  it('surfaces a rejection as the preview error', async () => {
    const post = vi
      .fn()
      .mockRejectedValue(new ApiError({ type: 'error', error: 'X', message: 'nope', status: 422 }));
    const api = { post } as unknown as ApiClient;
    const { result } = renderHook(() => useOrderPreview(api, REQ));
    await waitFor(() => expect(result.current.error?.message).toBe('nope'), { timeout: 1000 });
    expect(result.current.result).toBeNull();
    expect(result.current.notImplemented).toBe(false);
  });

  it('flags a 501 NOT_IMPLEMENTED as gateway-stubbed', async () => {
    const post = vi.fn().mockRejectedValue(
      new ApiError({
        type: 'error',
        error: 'NOT_IMPLEMENTED',
        message: 'stub',
        status: 501,
      }),
    );
    const api = { post } as unknown as ApiClient;
    const { result } = renderHook(() => useOrderPreview(api, REQ));
    await waitFor(() => expect(result.current.notImplemented).toBe(true), { timeout: 1000 });
  });
});

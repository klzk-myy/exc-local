import { fireEvent, render, screen } from '@testing-library/react';
import { describe, expect, it, vi } from 'vitest';

import { ApiError, NetworkError } from '@/lib/api';

import { ErrorBox } from './ErrorBox';

describe('<ErrorBox>', () => {
  it('renders nothing for a null error', () => {
    const { container } = render(<ErrorBox error={null} />);
    expect(container).toBeEmptyDOMElement();
  });

  it('surfaces ApiError code, request id and retry_after', () => {
    const err = new ApiError({
      type: 'error',
      error: 'RATE_LIMIT_TIER_EXCEEDED',
      message: 'Too many attempts',
      status: 429,
      request_id: 'req-abc',
      retry_after: 30,
    });
    render(<ErrorBox error={err} />);
    expect(screen.getByRole('alert')).toHaveTextContent('Too many attempts');
    expect(screen.getByRole('alert')).toHaveTextContent('code: RATE_LIMIT_TIER_EXCEEDED');
    expect(screen.getByRole('alert')).toHaveTextContent('request: req-abc');
    expect(screen.getByRole('alert')).toHaveTextContent('retry after 30s');
  });

  it('renders NetworkError guidance without a code', () => {
    render(<ErrorBox error={new NetworkError(new Error('socket reset'))} />);
    expect(screen.getByRole('alert')).toHaveTextContent('check your connection');
  });

  it('renders plain Error, string and unknown values', () => {
    const { rerender } = render(<ErrorBox error={new Error('plain boom')} />);
    expect(screen.getByRole('alert')).toHaveTextContent('plain boom');
    rerender(<ErrorBox error="string failure" />);
    expect(screen.getByRole('alert')).toHaveTextContent('string failure');
    rerender(<ErrorBox error={42} />);
    expect(screen.getByRole('alert')).toHaveTextContent('Unexpected error');
  });

  it('invokes onDismiss from the × button and hides it when absent', () => {
    const onDismiss = vi.fn();
    const { rerender } = render(<ErrorBox error="x" onDismiss={onDismiss} />);
    fireEvent.click(screen.getByRole('button', { name: 'Dismiss error' }));
    expect(onDismiss).toHaveBeenCalledOnce();
    rerender(<ErrorBox error="x" />);
    expect(screen.queryByRole('button', { name: 'Dismiss error' })).not.toBeInTheDocument();
  });
});
